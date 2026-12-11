#define DMOD_ENABLE_REGISTRATION ON
#include "dmdma_port.h"
#include "dmod.h"
#include "esp32p4_gdma.h"
#include <errno.h>
#include <string.h>

/*
 * dmdma_port for the ESP32-P4 (revision 3.x): the AHB-GDMA, one controller (0) with 3 streams; stream n is the channel pair n. The
 * direction of a transfer chooses the side: memory -> peripheral uses the OUT side, peripheral -> memory the IN side, memory -> memory
 * both (the IN side takes what the OUT side of the same channel sends). The AXI-GDMA (SPI, LCD, camera, the crypto, the PSRAM) is
 * not served yet.
 *
 * The GDMA works on linked lists of descriptors, 4092 bytes at most each: a transfer is cut into them. The peripheral is not addressed
 * by a register: `request` is its PERI_SEL (I3C0 0, UHCI0 2, I2S0 3, I2S1 4, I2S2 5, ADC0 8, RMT0 10) and the address on the
 * peripheral side of the transfer config is ignored.
 *
 * The memory: the internal RAM of this chip is seen through the L1 caches of the core, which the GDMA does not see. The buffers of a
 * transfer and the descriptors are therefore in the internal RAM seen through its uncached alias (the heap tagged "dma" of
 * dmod-boot: what the CPU writes there is in the RAM, what the GDMA writes the CPU reads), and the GDMA is given the address of the RAM
 * itself (the alias - 0x40000000: the GDMA accepts 0x40000000..0x4FFC0000 only). A buffer at a cached address is refused (-EINVAL):
 * nothing here could keep the caches coherent with the transfer. Source and destination widths are equal (the GDMA moves bytes); the
 * options of the STM32 DMA (flow controller of the peripheral, FIFO, bursts) are not supported (-ENOTSUP).
 *
 * The end of a transfer is read from the owner bits of the descriptors: the GDMA clears the owner bit of a descriptor it has finished
 * (the IN side always, the OUT side with auto write-back). A circular transfer is a ring of an even number of descriptors; the first
 * half finished is dmdma_event_half_complete, the second one dmdma_event_complete, and a finished half is given back to the GDMA.
 * get_remaining() of a receiving transfer is exact (the GDMA writes the length of what it put into a descriptor), of a sending one it
 * has the granularity of a descriptor.
 *
 * The flow controller of the peripheral (dmdma_flow_controller_peripheral) is the EOF of a receiving peripheral: the peripheral ends
 * the transfer before the buffer is full (the UHCI when the line of a UART goes idle, ...), the GDMA closes the descriptor it was
 * filling and the transfer is complete (dmdma_event_complete); element_count is the size of the buffer and get_remaining() tells what
 * of it is left. A sending transfer has no such end: -ENOTSUP.
 *
 * The interrupts of all the channels go to one line of the CLIC (ESP32P4_GDMA_LINE), which dmod-boot dispatches to
 * DMOD_IRQ_HANDLER(line).
 */

typedef struct
{
    bool                acquired;
    volatile bool       running;
    bool                circular;
    dmdma_direction_t   direction;
    gdma_desc_t        *tx;                 /* the OUT chain (the source of a memory -> peripheral or memory -> memory transfer) */
    gdma_desc_t        *rx;                 /* the IN chain (the destination of a peripheral -> memory or memory -> memory transfer) */
    uint32_t            count;              /* descriptors in a chain */
    uint32_t            width;
    int                 peri;               /* PERI_SEL in use, -1 none */
    uint32_t            part;               /* the bytes of a descriptor (the last one takes the rest) */
    uint32_t            bytes;              /* the bytes of the transfer */
    bool                peripheral_eof;     /* the peripheral ends the transfer (a receiving one): its EOF completes it */
} stream_t;

static stream_t streams[ESP32P4_GDMA_CHANNELS];
static unsigned acquired_streams;
static dmdma_port_interrupt_handler_t irq_handler;
static void *irq_user_ptr;

static inline volatile uint32_t *reg(uintptr_t address)
{
    return (volatile uint32_t *)address;
}

static bool valid(dmdma_controller_t controller, dmdma_stream_t stream)
{
    return controller == 0U && stream < ESP32P4_GDMA_CHANNELS;
}

/* The memory the GDMA may use: the internal RAM through its uncached alias */
static bool dma_ram(const void *address, size_t size)
{
    uintptr_t start = (uintptr_t)address;
    const uintptr_t low = ESP32P4_L2MEM_START + ESP32P4_UNCACHED_OFFSET;
    const uintptr_t high = ESP32P4_L2MEM_END + ESP32P4_UNCACHED_OFFSET;
    return start >= low && start < high && size <= high - start;
}

/* The address the GDMA is given for the memory the CPU sees at `address` (the uncached alias) */
static uint32_t hw_address(const void *address)
{
    return (uint32_t)((uintptr_t)address - ESP32P4_UNCACHED_OFFSET);
}

static void free_chains(stream_t *s)
{
    if (s->tx != NULL)
        Dmod_Free(s->tx);
    if (s->rx != NULL)
        Dmod_Free(s->rx);
    s->tx = NULL;
    s->rx = NULL;
    s->count = 0;
}

/* The owner bits of the descriptors [from, to) of the chain are all cleared: the GDMA has finished them */
static bool range_done(const gdma_desc_t *chain, uint32_t from, uint32_t to)
{
    for (uint32_t i = from; i < to; i++)
    {
        if (chain[i].dw0 & GDMA_DESC_OWNER)
            return false;
    }
    return true;
}

static void rearm(gdma_desc_t *chain, uint32_t from, uint32_t to, bool receive)
{
    for (uint32_t i = from; i < to; i++)
    {
        uint32_t size = chain[i].dw0 & 0xFFFU;
        chain[i].dw0 = size | (receive ? 0U : size << 12) | GDMA_DESC_OWNER;
    }
}

/* Cuts `bytes` at `buffer` into `count` descriptors of `part` bytes (the last one takes the rest); `next` of the last one loops when
 * circular. The addresses in the descriptors are the GDMA's (hw_address()); the chain itself is written through the alias. */
static void build_chain(gdma_desc_t *chain, uint32_t count, uint32_t part, const uint8_t *buffer, uint32_t bytes, bool receive, bool circular)
{
    uint32_t done = 0;

    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t size = bytes - done < part ? bytes - done : part;
        chain[i].dw0 = size | (receive ? 0U : size << 12) | GDMA_DESC_OWNER;
        chain[i].buffer = hw_address(buffer + done);
        chain[i].next = i + 1U < count ? hw_address(&chain[i + 1U]) : (circular ? hw_address(&chain[0]) : 0U);
        done += size;
    }
    if (!circular)
        chain[count - 1U].dw0 |= GDMA_DESC_SUC_EOF;
}

/* A memory-to-memory transfer needs the PERI_SEL of some peripheral that can do it (the GDMA ignores the requests of the others), one that
   no other running stream is bound to: the highest one that is free */
static uint32_t m2m_peri(unsigned stream)
{
    for (int id = (int)GDMA_PERI_MAX; id > 0; id--)
    {
        bool used = false;
        for (unsigned ch = 0; ch < ESP32P4_GDMA_CHANNELS; ch++)
        {
            if (ch != stream && streams[ch].running && streams[ch].peri == id)
                used = true;
        }
        if (!used)
            return (uint32_t)id;
    }
    return 0U;
}

static void channel_halt(unsigned ch)
{
    *reg(GDMA_IN_REG(ch, GDMA_LINK)) |= GDMA_INLINK_STOP;
    *reg(GDMA_OUT_REG(ch, GDMA_LINK)) |= GDMA_OUTLINK_STOP;
    *reg(GDMA_IN_INT(ch, GDMA_INT_ENA)) = 0;
    *reg(GDMA_OUT_INT(ch, GDMA_INT_ENA)) = 0;
    *reg(GDMA_IN_REG(ch, GDMA_CONF0)) |= GDMA_CONF0_RST;
    *reg(GDMA_IN_REG(ch, GDMA_CONF0)) &= ~GDMA_CONF0_RST;
    *reg(GDMA_OUT_REG(ch, GDMA_CONF0)) |= GDMA_CONF0_RST;
    *reg(GDMA_OUT_REG(ch, GDMA_CONF0)) &= ~GDMA_CONF0_RST;
    *reg(GDMA_IN_INT(ch, GDMA_INT_CLR)) = GDMA_IN_INT_ALL;
    *reg(GDMA_OUT_INT(ch, GDMA_INT_CLR)) = GDMA_OUT_INT_ALL;
}

static void controller_enable(bool enable)
{
    const uint32_t id = ESP32P4_CLIC_EXT_OFFSET + ESP32P4_GDMA_LINE;

    Dmod_EnterCritical();
    if (enable)
    {
        *reg(ESP32P4_SOC_CLK_CTRL1_REG) |= ESP32P4_AHB_PDMA_SYS_CLK_EN;
        *reg(ESP32P4_HP_RST_EN1_REG) |= ESP32P4_RST_EN_AHB_PDMA;
        *reg(ESP32P4_HP_RST_EN1_REG) &= ~ESP32P4_RST_EN_AHB_PDMA;
        *reg(GDMA_MISC_CONF) |= GDMA_MISC_CLK_EN;
        *reg(GDMA_MISC_CONF) |= GDMA_MISC_AHBM_RST_INTER;
        *reg(GDMA_MISC_CONF) &= ~GDMA_MISC_AHBM_RST_INTER;
        *reg(GDMA_INTR_MEM_START) = GDMA_MEM_START_DEFAULT;
        *reg(GDMA_INTR_MEM_END) = GDMA_MEM_END_DEFAULT;
        /* the sources to the line (the map register takes the id of the CLIC), the line on */
        for (unsigned ch = 0; ch < ESP32P4_GDMA_CHANNELS; ch++)
        {
            *reg(ESP32P4_INTMTX_MAP_REG(ESP32P4_GDMA_IN_SOURCE(ch))) = id;
            *reg(ESP32P4_INTMTX_MAP_REG(ESP32P4_GDMA_OUT_SOURCE(ch))) = id;
        }
        *reg(ESP32P4_CLIC_INT_CTRL_REG(id)) |= ESP32P4_CLIC_INT_IE;
    }
    else
    {
        *reg(ESP32P4_CLIC_INT_CTRL_REG(id)) &= ~ESP32P4_CLIC_INT_IE;
        *reg(GDMA_MISC_CONF) &= ~GDMA_MISC_CLK_EN;
        *reg(ESP32P4_SOC_CLK_CTRL1_REG) &= ~ESP32P4_AHB_PDMA_SYS_CLK_EN;
    }
    Dmod_ExitCritical();
}

dmod_dmdma_port_api_declaration(1.0, uint8_t, _get_stream_count, (dmdma_controller_t controller))
{
    return controller == 0U ? ESP32P4_GDMA_CHANNELS : 0U;
}

dmod_dmdma_port_api_declaration(1.0, bool, _supports_memory_to_memory, (dmdma_controller_t controller))
{
    return controller == 0U;
}

dmod_dmdma_port_api_declaration(1.0, int, _stream_acquire, (dmdma_controller_t controller, dmdma_stream_t stream))
{
    if (!valid(controller, stream))
        return -EINVAL;
    stream_t *s = &streams[stream];
    if (s->acquired)
        return -EBUSY;
    if (acquired_streams == 0U)
        controller_enable(true);
    acquired_streams++;
    memset(s, 0, sizeof(*s));
    s->peri = -1;
    s->acquired = true;
    channel_halt(stream);
    return 0;
}

dmod_dmdma_port_api_declaration(1.0, void, _stream_release, (dmdma_controller_t controller, dmdma_stream_t stream))
{
    if (!valid(controller, stream) || !streams[stream].acquired)
        return;
    stream_t *s = &streams[stream];
    s->running = false;
    channel_halt(stream);
    free_chains(s);
    s->acquired = false;
    if (--acquired_streams == 0U)
        controller_enable(false);
}

dmod_dmdma_port_api_declaration(1.0, int, _stream_start_ex,
                                (dmdma_controller_t controller, dmdma_stream_t stream, const dmdma_transfer_config_t *config,
                                 const dmdma_stream_options_t *options))
{
    if (!valid(controller, stream) || config == NULL)
        return -EINVAL;
    stream_t *s = &streams[stream];
    if (!s->acquired)
        return -ENODEV;
    if (options != NULL && (options->fifo_threshold != dmdma_fifo_direct ||
                            options->source_burst != dmdma_burst_single || options->destination_burst != dmdma_burst_single))
        return -ENOTSUP;

    bool m2m = config->direction == dmdma_direction_memory_to_memory;
    bool m2p = config->direction == dmdma_direction_memory_to_peripheral;
    /* the end by the peripheral: its EOF, of a receiving transfer only (the core has refused it for memory-to-memory and circular) */
    bool peripheral_eof = options != NULL && options->flow_controller == dmdma_flow_controller_peripheral;
    if (peripheral_eof && (m2p || m2m || config->circular))
        return -ENOTSUP;
    uint32_t width = (uint32_t)config->source_width;
    if (config->element_count == 0U || config->source_width != config->destination_width)
        return -EINVAL;
    if (config->element_count > 0x40000U / width)                      /* 256 kB */
        return -EINVAL;
    uint32_t bytes = (uint32_t)config->element_count * width;
    if (!m2m && config->request > GDMA_PERI_MAX)
        return -EINVAL;
    if (m2m && config->circular)
        return -ENOTSUP;

    /* the memory side(s): the internal RAM through its uncached alias, incrementing (the peripheral side has no address) */
    const uint8_t *src = m2m || m2p ? config->source_address : NULL;
    uint8_t *dst = m2m || !m2p ? config->destination_address : NULL;
    if ((src != NULL && !config->source_increment) || (dst != NULL && !config->destination_increment))
        return -ENOTSUP;
    if ((m2m || m2p) && (src == NULL || !dma_ram(src, bytes)))
        return -EINVAL;
    if ((m2m || !m2p) && (dst == NULL || !dma_ram(dst, bytes)))
        return -EINVAL;

    /* the shape of the chains */
    uint32_t count = (bytes + GDMA_DESC_SIZE_MAX - 1U) / GDMA_DESC_SIZE_MAX;
    if (config->circular)
        count = count < 2U ? 2U : (count + (count & 1U));          /* a ring of two halves at least; bytes has to give each a byte */
    if (config->circular && bytes < count)
        return -EINVAL;
    uint32_t part = (bytes + count - 1U) / count;

    /* a transfer that is running is replaced */
    s->running = false;
    channel_halt(stream);
    /* the same shape as the last one: the chains are only built again (no allocation: that is what an interrupt may do) */
    bool again = s->count == count && s->part == part && (src != NULL) == (s->tx != NULL) && (dst != NULL) == (s->rx != NULL);
    if (!again)
    {
        free_chains(s);
        if (src != NULL)
        {
            s->tx = Dmod_MallocTagged("dma", count * sizeof(gdma_desc_t));
            if (s->tx == NULL)
                return -ENOMEM;
        }
        if (dst != NULL)
        {
            s->rx = Dmod_MallocTagged("dma", count * sizeof(gdma_desc_t));
            if (s->rx == NULL)
            {
                free_chains(s);
                return -ENOMEM;
            }
        }
        if ((s->tx != NULL && !dma_ram(s->tx, count * sizeof(gdma_desc_t))) ||
            (s->rx != NULL && !dma_ram(s->rx, count * sizeof(gdma_desc_t))))
        {
            free_chains(s);
            return -ENOMEM;                                             /* the "dma" heap is not the uncached internal RAM */
        }
        s->count = count;
        s->part = part;
    }
    s->circular = config->circular;
    s->direction = config->direction;
    s->width = width;
    s->bytes = bytes;
    s->peripheral_eof = peripheral_eof;
    if (s->tx != NULL)
        build_chain(s->tx, count, part, src, bytes, false, config->circular);
    if (s->rx != NULL)
        build_chain(s->rx, count, part, dst, bytes, true, config->circular);

    uint32_t pri = (uint32_t)config->priority * 5U;                 /* low 0, medium 5, high 10, very high 15 */
    uint32_t peri = m2m ? m2m_peri(stream) : (uint32_t)config->request;
    s->peri = (int)peri;
    __asm__ __volatile__("fence rw, rw" ::: "memory");                /* the descriptors are in the RAM before the GDMA reads them */

    s->running = true;
    if (s->rx != NULL)
    {
        *reg(GDMA_IN_REG(stream, GDMA_CONF0)) = m2m ? GDMA_IN_CONF0_MEM_TRANS_EN : 0U;
        *reg(GDMA_IN_REG(stream, GDMA_IN_PERI_SEL)) = peri;
        *reg(GDMA_IN_REG(stream, GDMA_IN_PRI)) = pri;
        *reg(GDMA_IN_LINK_ADDR(stream)) = hw_address(s->rx);
        *reg(GDMA_IN_INT(stream, GDMA_INT_CLR)) = GDMA_IN_INT_ALL;
        *reg(GDMA_IN_INT(stream, GDMA_INT_ENA)) = GDMA_IN_INT_DONE | GDMA_IN_INT_SUC_EOF | GDMA_IN_INT_ERR_EOF | GDMA_IN_INT_DSCR_ERR
                                                | GDMA_IN_INT_RESP_ERR;
        *reg(GDMA_IN_REG(stream, GDMA_LINK)) |= GDMA_INLINK_START;
    }
    if (s->tx != NULL)
    {
        *reg(GDMA_OUT_REG(stream, GDMA_CONF0)) = GDMA_OUT_CONF0_AUTO_WRBACK;
        *reg(GDMA_OUT_REG(stream, GDMA_OUT_PERI_SEL)) = peri;
        *reg(GDMA_OUT_REG(stream, GDMA_OUT_PRI)) = pri;
        *reg(GDMA_OUT_LINK_ADDR(stream)) = hw_address(s->tx);
        *reg(GDMA_OUT_INT(stream, GDMA_INT_CLR)) = GDMA_OUT_INT_ALL;
        *reg(GDMA_OUT_INT(stream, GDMA_INT_ENA)) = GDMA_OUT_INT_DONE | GDMA_OUT_INT_DSCR_ERR | GDMA_OUT_INT_TOTAL_EOF | GDMA_OUT_INT_RESP_ERR;
        *reg(GDMA_OUT_REG(stream, GDMA_LINK)) |= GDMA_OUTLINK_START;
    }
    return 0;
}

dmod_dmdma_port_api_declaration(1.0, int, _stream_start,
                                (dmdma_controller_t controller, dmdma_stream_t stream, const dmdma_transfer_config_t *config))
{
    return dmdma_port_stream_start_ex(controller, stream, config, NULL);
}

dmod_dmdma_port_api_declaration(1.0, void, _stream_stop, (dmdma_controller_t controller, dmdma_stream_t stream))
{
    if (!valid(controller, stream) || !streams[stream].acquired)
        return;
    streams[stream].running = false;
    channel_halt(stream);                                           /* the descriptors are freed by the next start or the release */
}

dmod_dmdma_port_api_declaration(1.0, bool, _stream_is_busy, (dmdma_controller_t controller, dmdma_stream_t stream))
{
    return valid(controller, stream) && streams[stream].running;
}

dmod_dmdma_port_api_declaration(1.0, size_t, _stream_get_remaining, (dmdma_controller_t controller, dmdma_stream_t stream))
{
    if (!valid(controller, stream))
        return 0U;
    const stream_t *s = &streams[stream];
    bool receive = s->direction != dmdma_direction_memory_to_peripheral;
    const gdma_desc_t *chain = receive ? s->rx : s->tx;
    uint32_t bytes = 0;

    if (chain == NULL || s->width == 0U)
        return 0U;
    if (receive)
    {
        /* what the GDMA has put into the descriptors it has given back: their lengths (a descriptor closed by an EOF is shorter) */
        uint32_t done = 0;
        for (uint32_t i = 0; i < s->count; i++)
        {
            if (!(chain[i].dw0 & GDMA_DESC_OWNER))
                done += (chain[i].dw0 >> 12) & 0xFFFU;
        }
        return (done < s->bytes ? s->bytes - done : 0U) / s->width;
    }
    for (uint32_t i = 0; i < s->count; i++)
    {
        if (chain[i].dw0 & GDMA_DESC_OWNER)
            bytes += chain[i].dw0 & 0xFFFU;
    }
    return bytes / s->width;
}

dmod_dmdma_port_api_declaration(1.0, int, _add_interrupt_handler, (dmdma_port_interrupt_handler_t handler, void *user_ptr))
{
    if (handler == NULL)
        return -EINVAL;
    irq_handler = handler;
    irq_user_ptr = user_ptr;
    return 0;
}

dmod_dmdma_port_api_declaration(1.0, int, _remove_interrupt_handler, (void *user_ptr))
{
    if (irq_user_ptr == user_ptr)
    {
        irq_handler = NULL;
        irq_user_ptr = NULL;
    }
    return 0;
}

static void gdma_irq(void)
{
    for (unsigned ch = 0; ch < ESP32P4_GDMA_CHANNELS; ch++)
    {
        uint32_t in_st = *reg(GDMA_IN_INT(ch, GDMA_INT_ST));
        uint32_t out_st = *reg(GDMA_OUT_INT(ch, GDMA_INT_ST));
        if (in_st == 0U && out_st == 0U)
            continue;
        *reg(GDMA_IN_INT(ch, GDMA_INT_CLR)) = in_st;
        *reg(GDMA_OUT_INT(ch, GDMA_INT_CLR)) = out_st;

        stream_t *s = &streams[ch];
        if (!s->running)
            continue;

        uint32_t event = 0;
        if ((in_st & (GDMA_IN_INT_ERR_EOF | GDMA_IN_INT_DSCR_ERR | GDMA_IN_INT_RESP_ERR)) ||
            (out_st & (GDMA_OUT_INT_DSCR_ERR | GDMA_OUT_INT_RESP_ERR)))
        {
            event = dmdma_event_error;
            s->running = false;
        }
        else
        {
            bool receive = s->direction != dmdma_direction_memory_to_peripheral;
            gdma_desc_t *chain = receive ? s->rx : s->tx;
            uint32_t half = s->count / 2U;
            if (s->circular)
            {
                if (range_done(chain, 0, half))
                {
                    event |= dmdma_event_half_complete;
                    rearm(chain, 0, half, receive);
                }
                if (range_done(chain, half, s->count))
                {
                    event |= dmdma_event_complete;
                    rearm(chain, half, s->count, receive);
                }
            }
            else if (range_done(chain, 0, s->count) || (s->peripheral_eof && (in_st & GDMA_IN_INT_SUC_EOF)))
            {
                event = dmdma_event_complete;
                s->running = false;
            }
        }
        if (event != 0U && irq_handler != NULL)
            irq_handler(irq_user_ptr, 0, (dmdma_stream_t)ch, (dmdma_event_t)event);
    }
}

DMOD_IRQ_HANDLER(8)
{
    gdma_irq();
}
_Static_assert(ESP32P4_GDMA_LINE == 8UL, "DMOD_IRQ_HANDLER above is the line of esp32p4_gdma.h");

int dmod_init(const Dmod_Config_t *Config)
{
    (void)Config;
    Dmod_Printf("dmdma port module initialized (esp32p4)\n");
    return 0;
}

int dmod_deinit(void)
{
    for (unsigned i = 0; i < ESP32P4_GDMA_CHANNELS; i++)
        dmdma_port_stream_release(0, (dmdma_stream_t)i);
    Dmod_Printf("dmdma port module deinitialized (esp32p4)\n");
    return 0;
}
