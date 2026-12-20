/*
 * Host-side regression tests for LCDJunoG continuous DMA ring RX.
 *
 * Build (from repository root, after adding test/mocks to the include path):
 *   zig c++ -std=gnu++17 -Wall -Wextra -I test/mocks -I src \
 *     -DJUNO_D0=8 -DJUNO_RS=18 -DJUNO_CS1=19 -DJUNO_CS2=20 \
 *     -DLCDJUNOG_RX_RING_ALIGN=4 \
 *     test/test_lcd_rx_mock.cpp src/LCDJunoG.cpp -o test_lcd_rx_mock.exe
 *   ./test_lcd_rx_mock.exe
 * (-DLCDJUNOG_RX_RING_ALIGN=4 is only for host linkers such as PE/COFF that
 * cap static alignment at 4 KiB; target firmware uses full 8 KiB alignment.)
 *
 * The RP2040 PIO/DMA/IRQ APIs are replaced by the small mocks in test/mocks;
 * the test exercises LCDJunoG's ring indexing, wrap, overrun/resync,
 * RXSTALL handling, re-arm epoch arithmetic, CS independence and begin/end
 * cleanup logic. It does not validate real hardware timing.
 */

#include <cstdio>
#include <cstring>
#include <stdint.h>

#include "LCDJunoG.h"
#include "hardware/irq.h"

// ---------------------------------------------------------------------------
// Mock state and implementations
// ---------------------------------------------------------------------------

dma_hw_t mock_dma_hw;
dma_channel_config mock_dma_saved_cfg[NUM_DMA_CHANNELS_MOCK];
uintptr_t mock_dma_write_addr[NUM_DMA_CHANNELS_MOCK];
int mock_dma_claim_fail = 0;
int mock_dma_unclaim_count = 0;
int mock_dma_abort_count = 0;
int mock_dma_trigger_count = 0;
static bool mock_dma_claimed[NUM_DMA_CHANNELS_MOCK];

pio_hw_t mock_pio_hw[2];
int mock_pio_add_fail = 0;
int mock_pio_claim_sm_fail = 0;
int mock_pio_program_words[2] = {0, 0};
int mock_pio_remove_count = 0;
int mock_pio_sm_enabled[2][4] = {{0}};
int mock_pio_sm_exec_count = 0;
int mock_pio_restart_count = 0;
int mock_pio_clear_fifo_count = 0;
bool mock_pio_sm_claimed[2][4] = {{false}};

irq_handler_t mock_dma_irq_handler = nullptr;
int mock_irq_enabled = 0;
int mock_irq_shared_add_count = 0;
int mock_irq_exclusive_count = 0;
int mock_irq_disable_count = 0;

#define MOCK_RING_SIZE_MASK (0xFu << 20)
#define MOCK_RING_WRITE_SEL (1u << 24)

static int mock_pio_index(PIO pio) {
    return pio == &mock_pio_hw[1] ? 1 : 0;
}

pio_sm_config pio_get_default_sm_config(void) {
    pio_sm_config c;
    c.dummy = 0;
    return c;
}
void sm_config_set_wrap(pio_sm_config *c, uint wrap_target, uint wrap) {
    (void)c; (void)wrap_target; (void)wrap;
}
void sm_config_set_in_pins(pio_sm_config *c, uint pin) { (void)c; (void)pin; }
void sm_config_set_jmp_pin(pio_sm_config *c, uint pin) { (void)c; (void)pin; }
void sm_config_set_in_shift(pio_sm_config *c, bool shift_right, bool autopush, uint push_threshold) {
    (void)c; (void)shift_right; (void)autopush; (void)push_threshold;
}
void sm_config_set_fifo_join(pio_sm_config *c, uint join) { (void)c; (void)join; }

bool pio_can_add_program(PIO pio, const struct pio_program *program) {
    int idx = mock_pio_index(pio);
    return !mock_pio_add_fail && mock_pio_program_words[idx] + program->length <= 32;
}
uint pio_add_program(PIO pio, const struct pio_program *program) {
    if (!pio_can_add_program(pio, program)) {
        return (uint)-1;
    }
    int idx = mock_pio_index(pio);
    uint offset = (uint)mock_pio_program_words[idx];
    mock_pio_program_words[idx] += program->length;
    return offset;
}
void pio_remove_program(PIO pio, const struct pio_program *program, uint offset) {
    (void)offset;
    int idx = mock_pio_index(pio);
    mock_pio_program_words[idx] -= program->length;
    ++mock_pio_remove_count;
}
int pio_claim_unused_sm(PIO pio, bool required) {
    (void)required;
    if (mock_pio_claim_sm_fail) return -1;
    int idx = mock_pio_index(pio);
    for (int sm = 0; sm < 4; ++sm) {
        if (!mock_pio_sm_claimed[idx][sm]) {
            mock_pio_sm_claimed[idx][sm] = true;
            return sm;
        }
    }
    return -1;
}
void pio_sm_unclaim(PIO pio, uint sm) {
    mock_pio_sm_claimed[mock_pio_index(pio)][sm] = false;
}
void pio_sm_set_consecutive_pindirs(PIO pio, uint sm, uint pin_base, uint pin_count, bool is_out) {
    (void)pio; (void)sm; (void)pin_base; (void)pin_count; (void)is_out;
}
void pio_sm_set_pindirs_with_mask(PIO pio, uint sm, uint pin_values, uint pin_mask) {
    (void)pio; (void)sm; (void)pin_values; (void)pin_mask;
}
void pio_gpio_init(PIO pio, uint pin) { (void)pio; (void)pin; }
void pio_sm_init(PIO pio, uint sm, uint offset, const pio_sm_config *config) {
    (void)pio; (void)sm; (void)offset; (void)config;
}
void pio_sm_set_enabled(PIO pio, uint sm, bool enabled) {
    mock_pio_sm_enabled[mock_pio_index(pio)][sm] = enabled ? 1 : 0;
}
void pio_sm_restart(PIO pio, uint sm) { (void)pio; (void)sm; ++mock_pio_restart_count; }
void pio_sm_clear_fifos(PIO pio, uint sm) { (void)pio; (void)sm; ++mock_pio_clear_fifo_count; }
void pio_sm_exec(PIO pio, uint sm, uint16_t instr) { (void)pio; (void)sm; (void)instr; ++mock_pio_sm_exec_count; }
uint pio_get_dreq(PIO pio, uint sm, bool is_tx) {
    return (uint)(0x80u + mock_pio_index(pio) * 16u + sm * 4u + (is_tx ? 1u : 0u));
}

dma_channel_config dma_channel_get_default_config(uint channel) {
    (void)channel;
    dma_channel_config c;
    c.ctrl = 0;
    return c;
}
void channel_config_set_transfer_data_size(dma_channel_config *c, uint32_t size) {
    c->ctrl = (c->ctrl & ~(3u << 2)) | ((size & 3u) << 2);
}
void channel_config_set_read_increment(dma_channel_config *c, bool incr) {
    if (incr) c->ctrl |= (1u << 4); else c->ctrl &= ~(1u << 4);
}
void channel_config_set_write_increment(dma_channel_config *c, bool incr) {
    if (incr) c->ctrl |= (1u << 5); else c->ctrl &= ~(1u << 5);
}
void channel_config_set_dreq(dma_channel_config *c, uint dreq) {
    (void)c; (void)dreq;
}
void channel_config_set_ring(dma_channel_config *c, bool write, uint size_bits) {
    c->ctrl = (c->ctrl & ~MOCK_RING_SIZE_MASK) |
              ((size_bits & 0xFu) << 20) |
              (write ? MOCK_RING_WRITE_SEL : 0u);
}
void dma_channel_configure(uint channel, const dma_channel_config *config,
                           volatile void *write_addr, const volatile void *read_addr,
                           uint32_t transfer_count, bool trigger) {
    mock_dma_saved_cfg[channel] = *config;
    mock_dma_write_addr[channel] = (uintptr_t)write_addr;
    mock_dma_hw.ch[channel].write_addr = (uint32_t)(uintptr_t)write_addr;
    mock_dma_hw.ch[channel].read_addr = (uint32_t)(uintptr_t)read_addr;
    mock_dma_hw.ch[channel].transfer_count = transfer_count;
    mock_dma_hw.ch[channel].ctrl_trig = config->ctrl;
    if (trigger) ++mock_dma_trigger_count;
}
void dma_channel_set_trans_count(uint channel, uint32_t trans_count, bool trigger) {
    mock_dma_hw.ch[channel].transfer_count = trans_count;
    if (trigger) ++mock_dma_trigger_count;
}
void dma_channel_set_irq0_enabled(uint channel, bool enabled) {
    if (enabled) mock_dma_hw.inte0 |= (1u << channel);
    else mock_dma_hw.inte0 &= ~(1u << channel);
}
int dma_claim_unused_channel(bool required) {
    (void)required;
    if (mock_dma_claim_fail) return -1;
    for (int i = 0; i < NUM_DMA_CHANNELS_MOCK; ++i) {
        if (!mock_dma_claimed[i]) {
            mock_dma_claimed[i] = true;
            return i;
        }
    }
    return -1;
}
void dma_channel_unclaim(uint channel) {
    mock_dma_claimed[channel] = false;
    ++mock_dma_unclaim_count;
}
void dma_channel_abort(uint channel) {
    (void)channel;
    ++mock_dma_abort_count;
}

void irq_set_exclusive_handler(uint irq, irq_handler_t handler) {
    if (irq == DMA_IRQ_0) {
        mock_dma_irq_handler = handler;
        ++mock_irq_exclusive_count;
    }
}
void irq_add_shared_handler(uint irq, irq_handler_t handler, uint8_t order_priority) {
    (void)order_priority;
    if (irq == DMA_IRQ_0) {
        mock_dma_irq_handler = handler;
        ++mock_irq_shared_add_count;
    }
}
void irq_set_enabled(uint irq, bool enabled) {
    if (irq == DMA_IRQ_0) {
        mock_irq_enabled = enabled ? 1 : 0;
        if (!enabled) ++mock_irq_disable_count;
    }
}

// LCDJunoG.cpp exposes the global ISR.
extern void lcdjunog_dma_handler();

// ---------------------------------------------------------------------------
// Test helpers
// ---------------------------------------------------------------------------

static int g_failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

static void resetMocks() {
    std::memset(&mock_dma_hw, 0, sizeof(mock_dma_hw));
    std::memset(mock_dma_saved_cfg, 0, sizeof(mock_dma_saved_cfg));
    std::memset(mock_dma_write_addr, 0, sizeof(mock_dma_write_addr));
    mock_dma_claim_fail = 0;
    mock_dma_unclaim_count = 0;
    mock_dma_abort_count = 0;
    mock_dma_trigger_count = 0;
    for (int i = 0; i < NUM_DMA_CHANNELS_MOCK; ++i) mock_dma_claimed[i] = false;

    std::memset(mock_pio_hw, 0, sizeof(mock_pio_hw));
    mock_pio_add_fail = 0;
    mock_pio_claim_sm_fail = 0;
    mock_pio_program_words[0] = mock_pio_program_words[1] = 0;
    mock_pio_remove_count = 0;
    std::memset(mock_pio_sm_enabled, 0, sizeof(mock_pio_sm_enabled));
    mock_pio_sm_exec_count = 0;
    mock_pio_restart_count = 0;
    mock_pio_clear_fifo_count = 0;
    std::memset(mock_pio_sm_claimed, 0, sizeof(mock_pio_sm_claimed));
    mock_irq_shared_add_count = 0;
    mock_irq_exclusive_count = 0;
    mock_irq_disable_count = 0;
    // mock_dma_irq_handler / mock_irq_enabled are process-global in LCDJunoG
    // after the first read_async(), so keep them across test resets.
}

// Current monotonic producer sequence (number of words DMA has written).
static uint64_t mockProducer(const LCDJunoG &inst) {
    uint chan = inst._dma_chan;
    uint32_t remaining = mock_dma_hw.ch[chan].transfer_count;
    return inst._rx_epoch_base +
           (uint64_t)(LCDJUNOG_RX_DMA_MAX_TRANSFERS - remaining);
}

// Emulate one completed DMA word from the PIO RX FIFO into the ring.
static void mockProduce(LCDJunoG &inst, uint32_t word) {
    uint chan = inst._dma_chan;
    uint64_t p = mockProducer(inst);
    inst._rx_ring[(uint32_t)p & (LCDJUNOG_RX_RING_WORDS - 1u)] = word;
    mock_dma_hw.ch[chan].transfer_count--;
}

static void mockFireIrq(LCDJunoG &inst) {
    mock_dma_hw.ints0 |= (1u << inst._dma_chan);
    lcdjunog_dma_handler();
}

static void expectWord(LCDJunoG &inst, uint32_t expected) {
    uint32_t word = 0xDEADBEEFu;
    LCDJunoG::ReadResult r = inst.readNext(word);
    CHECK(r == LCDJunoG::ReadResult::Word);
    CHECK(word == expected);
}

static void expectEmpty(LCDJunoG &inst) {
    uint32_t word = 0xDEADBEEFu;
    CHECK(inst.readNext(word) == LCDJunoG::ReadResult::Empty);
    CHECK(word == 0xDEADBEEFu);
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void testBeginValidationAndErrors() {
    resetMocks();
    LCDJunoG d;

    CHECK(d.begin(8, pio1, 0) == LCDJunoG::ERR_INVALID_ARGUMENT);
    CHECK(d.begin(8, pio1, 3) == LCDJunoG::ERR_INVALID_ARGUMENT);
    CHECK(d.begin(23, pio1, 1) == LCDJunoG::ERR_INVALID_ARGUMENT);
    CHECK(mock_pio_program_words[1] == 0);
    CHECK(!mock_pio_sm_claimed[1][0]);
    CHECK(!mock_dma_claimed[0]);

    // readNext is Empty before read_async().
    CHECK(d.begin(8, pio1, 1) == LCDJunoG::SUCCESS);
    uint32_t word = 0x12345678u;
    CHECK(d.readNext(word) == LCDJunoG::ReadResult::Empty);
    CHECK(word == 0x12345678u);
    // Second begin on the same object must not leak resources.
    CHECK(d.begin(8, pio1, 1) == LCDJunoG::ERR_INVALID_ARGUMENT);
    d.end();

    resetMocks();
    LCDJunoG a;
    mock_pio_add_fail = 1;
    CHECK(a.begin(8, pio1, 1) == LCDJunoG::ERR_INSUFFICIENT_PRGM_MEM);
    CHECK(mock_pio_program_words[1] == 0);
    CHECK(!mock_pio_sm_claimed[1][0]);

    resetMocks();
    mock_pio_claim_sm_fail = 1;
    CHECK(a.begin(8, pio1, 1) == LCDJunoG::ERR_NO_SM_AVAILABLE);
    CHECK(mock_pio_program_words[1] == 0);
    CHECK(mock_pio_remove_count == 1);
    CHECK(!mock_dma_claimed[0]);

    resetMocks();
    mock_dma_claim_fail = 1;
    CHECK(a.begin(8, pio1, 1) == LCDJunoG::ERR_NO_DMA_CHANNEL);
    CHECK(mock_pio_program_words[1] == 0);
    CHECK(mock_pio_remove_count == 1);
    CHECK(!mock_pio_sm_claimed[1][0]);

    // Two instances consume both static ring slots; a third fails cleanly.
    resetMocks();
    LCDJunoG b, c;
    CHECK(a.begin(8, pio1, 1) == LCDJunoG::SUCCESS);
    CHECK(b.begin(8, pio1, 2) == LCDJunoG::SUCCESS);
    CHECK(mock_pio_program_words[1] == 8);
    CHECK(c.begin(8, pio1, 1) == LCDJunoG::ERR_NO_RX_BUFFER);
    CHECK(mock_pio_program_words[1] == 8);
    CHECK(mock_pio_remove_count == 1);
    CHECK(!mock_pio_sm_claimed[1][2]);
    CHECK(!mock_dma_claimed[2]);
    a.end();
    b.end();
    CHECK(c.begin(8, pio1, 1) == LCDJunoG::SUCCESS);
    c.end();
}

static void testRingWrapOrderingAndConfiguration() {
    resetMocks();
    LCDJunoG inst;
    CHECK(inst.begin(8, pio1, 1) == LCDJunoG::SUCCESS);
    inst.read_async();
    CHECK(inst._rx_started);
    CHECK(inst._rx_ring != nullptr);
#if LCDJUNOG_RX_RING_ALIGN >= LCDJUNOG_RX_RING_BYTES
    CHECK(((uintptr_t)inst._rx_ring % LCDJUNOG_RX_RING_BYTES) == 0);
#else
    CHECK(((uintptr_t)inst._rx_ring % LCDJUNOG_RX_RING_ALIGN) == 0);
#endif
    CHECK(mock_irq_shared_add_count == 1);
    CHECK(mock_irq_exclusive_count == 0);
    CHECK(mock_irq_enabled == 1);

    uint chan = inst._dma_chan;
    dma_channel_config cfg = mock_dma_saved_cfg[chan];
    CHECK((cfg.ctrl & MOCK_RING_SIZE_MASK) == (LCDJUNOG_RX_RING_SIZE_BITS << 20));
    CHECK((cfg.ctrl & MOCK_RING_WRITE_SEL) != 0);
    CHECK((cfg.ctrl & DMA_CH0_CTRL_TRIG_HIGH_PRIORITY_BITS) != 0);
    CHECK((mock_dma_hw.inte0 & (1u << chan)) != 0);
    CHECK(mock_pio_sm_enabled[1][inst._sm] == 1);

    // Calling read_async again must be a no-op (no PIO restart/FIFO clear).
    int exec_before = mock_pio_sm_exec_count;
    uint32_t trigger_before = (uint32_t)mock_dma_trigger_count;
    inst.read_async();
    CHECK(mock_pio_sm_exec_count == exec_before);
    CHECK((uint32_t)mock_dma_trigger_count == trigger_before);

    mockProduce(inst, 0x11111111u);
    mockProduce(inst, 0x22222222u);
    expectWord(inst, 0x11111111u);
    expectWord(inst, 0x22222222u);
    expectEmpty(inst);

    // Cross the ring boundary several times, one word at a time.
    const uint32_t total = LCDJUNOG_RX_RING_WORDS * 2u + 37u;
    for (uint32_t i = 0; i < total; ++i) {
        uint32_t value = 0xA0000000u + i;
        mockProduce(inst, value);
        expectWord(inst, value);
    }
    expectEmpty(inst);
    CHECK(inst.discontinuityEvents() == 0);
    CHECK(inst.wordsSkipped() == 0);
    inst.end();
}

static void testOverrunDiscontinuityAndSkippedCount() {
    resetMocks();
    LCDJunoG inst;
    CHECK(inst.begin(8, pio1, 1) == LCDJunoG::SUCCESS);
    inst.read_async();

    const uint32_t ring_words = LCDJUNOG_RX_RING_WORDS;
    const uint32_t safe_words = ring_words - 1u;

    // Exactly RING_WORDS-1 unread words is the safe limit.
    for (uint32_t i = 0; i < safe_words; ++i) {
        mockProduce(inst, 0x10000000u + i);
    }
    for (uint32_t i = 0; i < safe_words; ++i) {
        expectWord(inst, 0x10000000u + i);
    }
    expectEmpty(inst);
    CHECK(inst.discontinuityEvents() == 0);

    // Produce more than the ring can hold without consuming: the oldest
    // words are lost and readNext must report a discontinuity before the
    // oldest still-valid word.
    const uint32_t extra = 10u;
    for (uint32_t j = 0; j < ring_words + extra; ++j) {
        mockProduce(inst, 0xB0000000u + j);
    }
    uint32_t word = 0;
    CHECK(inst.readNext(word) == LCDJunoG::ReadResult::Discontinuity);
    CHECK(word == 0);
    CHECK(inst.discontinuityEvents() == 1);
    CHECK(inst.wordsSkipped() == extra + 1u);

    for (uint32_t j = extra + 1u; j < ring_words + extra; ++j) {
        expectWord(inst, 0xB0000000u + j);
    }
    expectEmpty(inst);
    CHECK(inst.discontinuityEvents() == 1);
    inst.end();
}

static void testRxStallHandling() {
    resetMocks();
    LCDJunoG inst;
    CHECK(inst.begin(8, pio1, 1) == LCDJunoG::SUCCESS);
    inst.read_async();

    mockProduce(inst, 0x00000001u);
    mockProduce(inst, 0x00000002u);
    mockProduce(inst, 0x00000003u);

    PIO pio = inst._pio;
    uint sm = inst._sm;
    uint chan = inst._dma_chan;
    pio->fstat = (1u << sm);
    pio->fdebug.set(1u << sm);

    // RXSTALL recovery must discard all buffered pre-gap words (including
    // words still in the PIO FIFO), quiesce SM/DMA and restart a fresh epoch.
    // It must report Discontinuity immediately, even while RXFULL is set.
    uint32_t word = 0xCAFEBABEu;
    CHECK(inst.readNext(word) == LCDJunoG::ReadResult::Discontinuity);
    CHECK(word == 0xCAFEBABEu);
    CHECK((uint32_t)pio->fdebug == 0);
    CHECK(inst.discontinuityEvents() == 1);
    CHECK(inst.wordsSkipped() == 3);
    CHECK(inst._rx_epoch_base == 0);
    CHECK(inst._rx_read_seq == 0);
    CHECK(inst._rx_epoch_seq == 0);
    CHECK(mock_dma_abort_count == 1);
    CHECK(mock_pio_restart_count == 2);      // read_async + recovery
    CHECK(mock_pio_clear_fifo_count == 2);   // read_async + recovery
    CHECK(mock_dma_write_addr[chan] == (uintptr_t)inst._rx_ring);
    CHECK((mock_dma_saved_cfg[chan].ctrl & MOCK_RING_SIZE_MASK) ==
          (LCDJUNOG_RX_RING_SIZE_BITS << 20));
    CHECK((mock_dma_saved_cfg[chan].ctrl & DMA_CH0_CTRL_TRIG_HIGH_PRIORITY_BITS) != 0);
    CHECK((mock_dma_hw.inte0 & (1u << chan)) != 0);
    CHECK(mock_dma_hw.ch[chan].transfer_count == LCDJUNOG_RX_DMA_MAX_TRANSFERS);
    CHECK(mock_pio_sm_enabled[1][sm] == 1);
    CHECK(mock_irq_enabled == 1);

    // None of the pre-gap ring words may be delivered after recovery.
    expectEmpty(inst);
    mockProduce(inst, 0x00000004u);
    expectWord(inst, 0x00000004u);
    expectEmpty(inst);
    CHECK(inst.discontinuityEvents() == 1);
    inst.end();
}

static void testCounterExpiryRearmContinuity() {
    resetMocks();
    LCDJunoG inst;
    CHECK(inst.begin(8, pio1, 1) == LCDJunoG::SUCCESS);
    inst.read_async();

    const uint64_t max_count = LCDJUNOG_RX_DMA_MAX_TRANSFERS;
    uint chan = inst._dma_chan;

    // Fast-forward to just before the 32-bit DMA transfer counter expires.
    mock_dma_hw.ch[chan].transfer_count = 1;
    inst._rx_read_seq = max_count - 2u;
    inst._rx_ring[(uint32_t)(max_count - 2u) & (LCDJUNOG_RX_RING_WORDS - 1u)] = 0x0BADF00Du;
    expectWord(inst, 0x0BADF00Du);

    // Last word of the first epoch.
    mockProduce(inst, 0x0BADF00Eu);
    CHECK(mock_dma_hw.ch[chan].transfer_count == 0);
    expectWord(inst, 0x0BADF00Eu);
    expectEmpty(inst);

    // Completion IRQ re-arms the count without resetting the ring address.
    mockFireIrq(inst);
    CHECK((mock_dma_hw.ints0 & (1u << chan)) == 0);
    CHECK(mock_dma_hw.ch[chan].transfer_count == LCDJUNOG_RX_DMA_MAX_TRANSFERS);
    CHECK(inst.dmaRearms() == 1);
    CHECK(inst._rx_epoch_base == max_count);
    expectEmpty(inst);

    // Sequence numbers and ring indices continue seamlessly across the epoch.
    mockProduce(inst, 0x0BADF010u);
    expectWord(inst, 0x0BADF010u);
    mockProduce(inst, 0x0BADF011u);
    expectWord(inst, 0x0BADF011u);
    expectEmpty(inst);
    CHECK(inst.discontinuityEvents() == 0);
    inst.end();
}

static void testCsIndependenceAndSimultaneousRearm() {
    resetMocks();
    LCDJunoG cs1, cs2;
    CHECK(cs1.begin(8, pio1, 1) == LCDJunoG::SUCCESS);
    CHECK(cs2.begin(8, pio1, 2) == LCDJunoG::SUCCESS);
    cs1.read_async();
    cs2.read_async();

    CHECK(cs1._dma_chan != cs2._dma_chan);
    CHECK(cs1._sm != cs2._sm);
    CHECK(cs1._rx_ring != cs2._rx_ring);
    CHECK(cs1._rx_ring_slot != cs2._rx_ring_slot);
#if LCDJUNOG_RX_RING_ALIGN >= LCDJUNOG_RX_RING_BYTES
    CHECK(((uintptr_t)cs1._rx_ring % LCDJUNOG_RX_RING_BYTES) == 0);
    CHECK(((uintptr_t)cs2._rx_ring % LCDJUNOG_RX_RING_BYTES) == 0);
#else
    CHECK(((uintptr_t)cs1._rx_ring % LCDJUNOG_RX_RING_ALIGN) == 0);
    CHECK(((uintptr_t)cs2._rx_ring % LCDJUNOG_RX_RING_ALIGN) == 0);
#endif
    CHECK(mock_dma_irq_handler != nullptr);
    CHECK(mock_irq_enabled == 1);

    mockProduce(cs1, 0xAAAA0001u);
    mockProduce(cs2, 0xBBBB0001u);
    mockProduce(cs1, 0xAAAA0002u);
    expectWord(cs1, 0xAAAA0001u);
    expectWord(cs2, 0xBBBB0001u);
    expectWord(cs1, 0xAAAA0002u);
    expectEmpty(cs1);
    expectEmpty(cs2);

    // Force both channels to their completion boundary together.
    const uint64_t max_count = LCDJUNOG_RX_DMA_MAX_TRANSFERS;
    cs1._rx_read_seq = max_count;
    cs2._rx_read_seq = max_count;
    mock_dma_hw.ch[cs1._dma_chan].transfer_count = 0;
    mock_dma_hw.ch[cs2._dma_chan].transfer_count = 0;
    mock_dma_hw.ints0 |= (1u << cs1._dma_chan) | (1u << cs2._dma_chan);
    lcdjunog_dma_handler();
    CHECK(mock_dma_hw.ints0 == 0);
    CHECK(cs1.dmaRearms() == 1);
    CHECK(cs2.dmaRearms() == 1);
    CHECK(cs1._rx_epoch_base == max_count);
    CHECK(cs2._rx_epoch_base == max_count);
    CHECK(mock_dma_hw.ch[cs1._dma_chan].transfer_count == max_count);
    CHECK(mock_dma_hw.ch[cs2._dma_chan].transfer_count == max_count);

    mockProduce(cs1, 0xAAAA0003u);
    mockProduce(cs2, 0xBBBB0002u);
    expectWord(cs1, 0xAAAA0003u);
    expectWord(cs2, 0xBBBB0002u);
    expectEmpty(cs1);
    expectEmpty(cs2);

    // A foreign DMA_IRQ_0 channel bit must not be cleared by our handler.
    const uint32_t foreign_bit = 1u << 5;
    mock_dma_hw.ints0 |= foreign_bit;
    lcdjunog_dma_handler();
    CHECK((mock_dma_hw.ints0 & foreign_bit) != 0);
    CHECK(cs1.dmaRearms() == 1);
    CHECK(cs2.dmaRearms() == 1);
    mock_dma_hw.ints0 = foreign_bit; // acknowledge in the mock for cleanup

    cs1.end();
    cs2.end();
}

static void testEndReleasesResourcesAndIsIdempotent() {
    resetMocks();
    LCDJunoG inst;
    CHECK(inst.begin(8, pio1, 1) == LCDJunoG::SUCCESS);
    inst.read_async();
    uint chan = inst._dma_chan;
    uint sm = inst._sm;
    mock_irq_disable_count = 0;
    inst.end();

    CHECK(!inst._rx_started);
    CHECK(inst._rx_ring == nullptr);
    CHECK(mock_dma_abort_count == 1);
    CHECK(mock_irq_disable_count >= 1);
    CHECK(mock_irq_enabled == 1);
    CHECK(!mock_dma_claimed[chan]);
    CHECK(!mock_pio_sm_claimed[1][sm]);
    CHECK(mock_pio_program_words[1] == 0);
    CHECK(mock_dma_hw.inte0 == 0);

    uint32_t word = 0;
    CHECK(inst.readNext(word) == LCDJunoG::ReadResult::Empty);

    // Calling end twice must be safe.
    inst.end();
    CHECK(mock_dma_unclaim_count == 1);

    // The released ring slot can be reused.
    CHECK(inst.begin(8, pio1, 1) == LCDJunoG::SUCCESS);
    inst.end();
}

int main() {
    testBeginValidationAndErrors();
    testRingWrapOrderingAndConfiguration();
    testOverrunDiscontinuityAndSkippedCount();
    testRxStallHandling();
    testCounterExpiryRearmContinuity();
    testCsIndependenceAndSimultaneousRearm();
    testEndReleasesResourcesAndIsIdempotent();

    if (g_failures == 0) {
        std::puts("all LCD RX mock tests passed");
        return 0;
    }
    std::fprintf(stderr, "%d test(s) failed\n", g_failures);
    return 1;
}
