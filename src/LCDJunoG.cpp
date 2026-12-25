/*
 * Copyright (c) 2021 Jostein Løwer 
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "LCDJunoG.h"
#include "LCDJunoG.pio.h"
#include "constants.h"

#if defined(ARDUINO_ARCH_MBED)
  #include <clocks.h>
  #include <irq.h>
  #include <Arduino.h> // REMOVE ME
#else
  #include "pico/time.h"
  #include "hardware/clocks.h"
  #include "hardware/irq.h"
#endif

/*
This array tells the interrupt handler which instance has interrupted.
The interrupt handler has only the ints0 register to go on, so this array needs as many spots as there are DMA channels. 
*/
#define NUM_DMA_CHANS 12
LCDJunoG * volatile active_inputs[NUM_DMA_CHANS] = {nullptr};
static bool lcdjunog_dma_irq_installed = false;

// Number of words that can be safely delivered before the next DMA write
// could target the consumer's cell. One slot of the ring is kept as a guard
// against a DMA write in flight to the oldest slot while the CPU reads it.
#define LCDJUNOG_RX_SAFE_WORDS (LCDJUNOG_RX_RING_WORDS - 1u)

static_assert((LCDJUNOG_RX_RING_WORDS & (LCDJUNOG_RX_RING_WORDS - 1u)) == 0u,
              "RX ring word count must be a power of two");
static_assert((1u << LCDJUNOG_RX_RING_SIZE_BITS) == LCDJUNOG_RX_RING_BYTES,
              "RX ring DMA wrap size must match ring byte size");
static_assert(LCDJUNOG_RX_RING_BYTES <= 32768u,
              "RP2040 DMA ring wrap size is limited to 32 KiB");
static_assert(LCDJUNOG_RX_RING_BYTES >= 4u * 4u,
              "RP2040 DMA ring wrap size must be at least 4 words");

// Up to two LCDJunoG instances (CS1 and CS2).  Each ring is a standalone
// power-of-two-sized aligned object, so an array of them has no per-instance
// tail padding and each element satisfies the DMA wrap alignment.
#define LCDJUNOG_MAX_RX_INSTANCES 2u
struct alignas(LCDJUNOG_RX_RING_ALIGN) LcdRxRingStorage {
    volatile uint32_t words[LCDJUNOG_RX_RING_WORDS];
};
static_assert(sizeof(LcdRxRingStorage) == LCDJUNOG_RX_RING_BYTES,
              "RX ring storage must not contain padding");
static_assert(alignof(LcdRxRingStorage) >= LCDJUNOG_RX_RING_ALIGN,
              "RX ring storage must be aligned for DMA ring wrapping");

static LcdRxRingStorage lcdjunog_rx_rings[LCDJUNOG_MAX_RX_INSTANCES];
static bool lcdjunog_rx_ring_used[LCDJUNOG_MAX_RX_INSTANCES] = {false, false};

static inline void lcdjunog_compiler_barrier() {
    __asm__ __volatile__("" ::: "memory");
}

static inline void lcdjunog_data_barrier() {
#if defined(__arm__) || defined(__ARM_ARCH)
    __asm__ __volatile__("dmb" ::: "memory");
#else
    __asm__ __volatile__("" ::: "memory");
#endif
}

static inline void lcdjunog_saturating_add(uint32_t &acc, uint64_t delta) {
    if (acc == 0xFFFFFFFFu) return;
    if (delta >= (uint64_t)(0xFFFFFFFFu - acc)) {
        acc = 0xFFFFFFFFu;
    } else {
        acc += (uint32_t)delta;
    }
}

// Monotonic 64-bit producer sequence number: base of the current DMA epoch
// plus the number of transfers completed in that epoch. A seqlock coordinates
// with the rare DMA completion IRQ that re-arms the epoch.
static uint64_t lcdjunog_snapshot_producer(LCDJunoG *instance) {
    uint32_t seq1, seq2;
    uint64_t base;
    uint32_t remaining;
    uint chan = instance->_dma_chan;

    do {
        seq1 = instance->_rx_epoch_seq;
        lcdjunog_data_barrier();
        base = instance->_rx_epoch_base;
        remaining = dma_hw->ch[chan].transfer_count;
        lcdjunog_compiler_barrier();
        seq2 = instance->_rx_epoch_seq;
    } while (seq1 != seq2 || (seq1 & 1u) != 0u);

    return base + (uint64_t)(uint32_t)(LCDJUNOG_RX_DMA_MAX_TRANSFERS - remaining);
}

static void lcdjunog_configure_dma_ring(LCDJunoG *instance) {
    // setup dma: continuous ring-buffer receive, paced by PIO RX DREQ
    dma_channel_config cfg = dma_channel_get_default_config(instance->_dma_chan);

    // Reading from constant address, writing to incrementing byte addresses
    channel_config_set_transfer_data_size(&cfg, DMA_SIZE_32);
    channel_config_set_read_increment(&cfg, false);
    channel_config_set_write_increment(&cfg, true);

    // Pace transfers based on DREQ_PIO0_RX0 (or whichever pio and sm we are using)
    channel_config_set_dreq(&cfg, pio_get_dreq(instance->_pio, instance->_sm, false));

    // Wrap the write address inside the LCDJunoG-owned ring.
    channel_config_set_ring(&cfg, true, LCDJUNOG_RX_RING_SIZE_BITS);

    // Prefer RX DMA over other DMA traffic to drain the PIO FIFO promptly.
    // Set the CTRL bit directly for compatibility with older Pico SDKs that
    // do not provide channel_config_set_high_priority().
    cfg.ctrl |= DMA_CH0_CTRL_TRIG_HIGH_PRIORITY_BITS;

    dma_channel_configure(
        instance->_dma_chan,
        &cfg,
        (volatile void *)instance->_rx_ring,
        &instance->_pio->rxf[instance->_sm],
        LCDJUNOG_RX_DMA_MAX_TRANSFERS,
        false
    );
}

static void lcdjunog_start_dma_ring(LCDJunoG *instance) {
    dma_channel_set_trans_count(instance->_dma_chan, LCDJUNOG_RX_DMA_MAX_TRANSFERS, true);
}

// Recover from a PIO RXSTALL (blocking PUSH while the RX FIFO was full).
// The FIFO can still hold up to 7-8 pre-gap words when RXFULL clears, so simply
// skipping to the current producer would later deliver those stale words as if
// they followed the gap. Instead stop the SM, abort DMA, discard FIFO/ring
// contents and restart both from a clean epoch. Normal continuous receive never
// takes this path.
static void lcdjunog_recover_rx_stall(LCDJunoG *instance) {
    if (lcdjunog_dma_irq_installed) {
        irq_set_enabled(DMA_IRQ_0, false);
    }

    pio_sm_set_enabled(instance->_pio, instance->_sm, false);
    dma_channel_set_irq0_enabled(instance->_dma_chan, false);
    dma_channel_abort(instance->_dma_chan);
    dma_hw->ints0 = 1u << instance->_dma_chan;

    uint64_t p = lcdjunog_snapshot_producer(instance);
    if (p > instance->_rx_read_seq) {
        lcdjunog_saturating_add(instance->_rx_words_skipped, p - instance->_rx_read_seq);
    }
    lcdjunog_saturating_add(instance->_rx_discontinuity_events, 1u);

    // Drop every buffered pre-gap word and reset the PIO program to its start.
    pio_sm_restart(instance->_pio, instance->_sm);
    pio_sm_clear_fifos(instance->_pio, instance->_sm);
    pio_sm_exec(instance->_pio, instance->_sm, pio_encode_jmp(instance->_prgm_offset));
    instance->_pio->fdebug = (1u << instance->_sm);

    // Start a fresh sequence/ring epoch at the ring base.
    instance->_rx_epoch_seq = 0;
    instance->_rx_epoch_base = 0;
    instance->_rx_read_seq = 0;
    lcdjunog_configure_dma_ring(instance);
    dma_hw->ints0 = 1u << instance->_dma_chan;
    dma_channel_set_irq0_enabled(instance->_dma_chan, true);
    lcdjunog_start_dma_ring(instance);
    pio_sm_set_enabled(instance->_pio, instance->_sm, true);

    if (lcdjunog_dma_irq_installed) {
        irq_set_enabled(DMA_IRQ_0, true);
    }
}

static void lcdjunog_dma_rearm(LCDJunoG *instance) {
    uint chan = instance->_dma_chan;

    // Seqlock odd: epoch/base/count are being updated.
    instance->_rx_epoch_seq = instance->_rx_epoch_seq + 1u;
    lcdjunog_data_barrier();

    instance->_rx_epoch_base = instance->_rx_epoch_base + LCDJUNOG_RX_DMA_MAX_TRANSFERS;

    // Only the count (reload and live) is reloaded/triggered. The write address
    // is intentionally left at its ring-wrapped position; resetting it would
    // break the ring indexing.
    dma_channel_set_trans_count(chan, LCDJUNOG_RX_DMA_MAX_TRANSFERS, true);

    instance->_rx_dma_rearms = instance->_rx_dma_rearms + 1u;

    lcdjunog_data_barrier();
    instance->_rx_epoch_seq = instance->_rx_epoch_seq + 1u;
}

LCDJunoG::return_code LCDJunoG::begin(uint pin, PIO pio, uint cs)
{
    if (cs != 1 && cs != 2) {
        return ERR_INVALID_ARGUMENT;
    }
    if (_begun) {
        return ERR_INVALID_ARGUMENT;
    }
    // D0-D7 must fit in the PIO's 32-pin input window and on RP2040 GPIOs.
    if (pin > 22) {
        return ERR_INVALID_ARGUMENT;
    }

    auto *program = (cs == 1) ? &LCDJunoG_cs1_program : &LCDJunoG_cs2_program;
    uint offset = 0;

    if (!_prgm_loaded) {
        if (!pio_can_add_program(pio, program)) {
            return ERR_INSUFFICIENT_PRGM_MEM;
        }
        int added = (int)pio_add_program(pio, program);
        if (added < 0) {
            return ERR_INSUFFICIENT_PRGM_MEM;
        }
        offset = (uint)added;
        _prgm_offset = offset;
        _prgm_loaded = true;
    } else {
        offset = _prgm_offset;
    }

    int sm = pio_claim_unused_sm(pio, false);
    if (sm == -1) {
        if (_prgm_loaded) {
            pio_remove_program(pio, program, _prgm_offset);
            _prgm_loaded = false;
            _prgm_offset = 0;
        }
        return ERR_NO_SM_AVAILABLE;
    }

    int chan = dma_claim_unused_channel(false);
    if (chan < 0 || chan >= NUM_DMA_CHANS || active_inputs[chan] != nullptr) {
        if (chan >= 0) {
            dma_channel_unclaim((uint)chan);
        }
        pio_sm_unclaim(pio, (uint)sm);
        if (_prgm_loaded) {
            pio_remove_program(pio, program, _prgm_offset);
            _prgm_loaded = false;
            _prgm_offset = 0;
        }
        return ERR_NO_DMA_CHANNEL;
    }

    uint ring_slot = LCDJUNOG_MAX_RX_INSTANCES;
    for (uint i = 0; i < LCDJUNOG_MAX_RX_INSTANCES; ++i) {
        if (!lcdjunog_rx_ring_used[i]) {
            ring_slot = i;
            break;
        }
    }
    if (ring_slot >= LCDJUNOG_MAX_RX_INSTANCES) {
        dma_channel_unclaim((uint)chan);
        pio_sm_unclaim(pio, (uint)sm);
        if (_prgm_loaded) {
            pio_remove_program(pio, program, _prgm_offset);
            _prgm_loaded = false;
            _prgm_offset = 0;
        }
        return ERR_NO_RX_BUFFER;
    }

    // Set this pin's GPIO function (connect PIO to the pad)
    pio_sm_set_consecutive_pindirs(pio, (uint)sm, pin, 8, false);
    pio_sm_set_pindirs_with_mask(pio, (uint)sm, 0, 1 << RS_PIN_RELATIVE_POSITION);
    {
        uint32_t pin_offset;
        // init Data Pins
        for ( pin_offset = 0; pin_offset < 8; pin_offset++ )
        {
            pio_gpio_init( pio, pin + pin_offset );
        }
        // init RS Pin
        pio_gpio_init( pio, JUNO_RS);
    }

    //eddi- gpio_pull_up(pin);

    // Generate the default PIO state machine config provided by pioasm
    pio_sm_config sm_conf;
    if (cs == 1) 
        sm_conf = LCDJunoG_cs1_program_get_default_config(_prgm_offset);
    else
        sm_conf = LCDJunoG_cs2_program_get_default_config(_prgm_offset);
    sm_config_set_in_pins(&sm_conf, pin); // for WAIT, IN
    sm_config_set_jmp_pin(&sm_conf, pin); // for JMP

    // Setup the side-set pins for the PIO state machine
    // Shift to right, autopush disabled
    sm_config_set_in_shift(&sm_conf, true, false, 32);
    // Deeper FIFO as we're not doing any TX
    sm_config_set_fifo_join(&sm_conf, PIO_FIFO_JOIN_RX);

    // Load our configuration, jump to the start of the program and run the State Machine
    pio_sm_init(pio, (uint)sm, _prgm_offset, &sm_conf);

    _pio = pio;
    _sm = (uint)sm;
    _cs = cs;
    _pin = pin;
    _dma_chan = (uint)chan;
    _rx_ring = lcdjunog_rx_rings[ring_slot].words;
    _rx_ring_slot = ring_slot;
    lcdjunog_rx_ring_used[ring_slot] = true;
    _rx_started = false;
    _rx_read_seq = 0;
    _rx_epoch_seq = 0;
    _rx_epoch_base = 0;
    _rx_discontinuity_events = 0;
    _rx_words_skipped = 0;
    _rx_dma_rearms = 0;

    active_inputs[chan] = this;
    _begun = true;

    return SUCCESS;
}

void lcdjunog_dma_handler() {
    // Snapshot the pending bits so two channels that complete together are
    // both serviced without clearing each other's interrupt. Only bits owned by
    // LCDJunoG are acknowledged; other users of DMA_IRQ_0 keep their pending
    // bits so a shared handler can service them.
    uint32_t pending = dma_hw->ints0;
    for (int i = 0; i < NUM_DMA_CHANS; i++) {
        uint32_t bit = 1u << i;
        if ((pending & bit) == 0) continue;
        LCDJunoG *instance = active_inputs[i];
        if (instance == nullptr) continue;

        dma_hw->ints0 = bit;

        if (instance->_rx_started) {
            lcdjunog_dma_rearm(instance);
        }
    }
}

void LCDJunoG::read_async() {
    if (!_begun || _rx_started || _rx_ring == nullptr) {
        return;
    }

    // PIO synchronization and FIFO clearing happen only here, at
    // initialization. The receive path resets PIO/FIFO only on RXSTALL
    // recovery, never during normal continuous reception.
    pio_sm_set_enabled(_pio, _sm, false);
    pio_sm_restart(_pio, _sm);
    pio_sm_clear_fifos(_pio, _sm);
    pio_sm_exec(_pio, _sm, pio_encode_jmp(_prgm_offset));

    // Clear any stale sticky RXSTALL flag for this state machine.
    _pio->fdebug = (1u << _sm);

    _rx_read_seq = 0;
    _rx_epoch_seq = 0;
    _rx_epoch_base = 0;
    _rx_discontinuity_events = 0;
    _rx_words_skipped = 0;
    _rx_dma_rearms = 0;

    dma_channel_set_irq0_enabled(_dma_chan, false);
    dma_hw->ints0 = 1u << _dma_chan;
    lcdjunog_configure_dma_ring(this);

    if (!lcdjunog_dma_irq_installed) {
        // Shared handler: DMA_IRQ_0 is a shared peripheral interrupt, so
        // another DMA user can add its own handler without being clobbered.
        irq_add_shared_handler(DMA_IRQ_0, lcdjunog_dma_handler,
                               PICO_SHARED_IRQ_HANDLER_DEFAULT_ORDER_PRIORITY);
        irq_set_enabled(DMA_IRQ_0, true);
        lcdjunog_dma_irq_installed = true;
    }

    dma_channel_set_irq0_enabled(_dma_chan, true);

    _rx_started = true;

    // Start DMA first so the FIFO is drained as soon as PIO pushes.
    lcdjunog_start_dma_ring(this);
    pio_sm_set_enabled(_pio, _sm, true);
}

LCDJunoG::ReadResult LCDJunoG::readNext(uint32_t &word) {
    if (!_rx_started || _rx_ring == nullptr) {
        return ReadResult::Empty;
    }

    // PIO PUSH is blocking. If the RX FIFO filled, the SM stalled and may
    // have missed CS edges; RXSTALL is the hardware's sticky record of that.
    if ((_pio->fdebug & (1u << _sm)) != 0u) {
        lcdjunog_recover_rx_stall(this);
        return ReadResult::Discontinuity;
    }

    uint64_t p1 = lcdjunog_snapshot_producer(this);
    if (p1 <= _rx_read_seq) {
        return ReadResult::Empty;
    }
    if (p1 - _rx_read_seq > LCDJUNOG_RX_SAFE_WORDS) {
        // Producer wrapped over unread words (or the ring is completely full
        // and the oldest cell is the producer's next write target).
        uint64_t safe_start = p1 - LCDJUNOG_RX_SAFE_WORDS;
        lcdjunog_saturating_add(_rx_words_skipped, safe_start - _rx_read_seq);
        _rx_read_seq = safe_start;
        lcdjunog_saturating_add(_rx_discontinuity_events, 1u);
        return ReadResult::Discontinuity;
    }

    lcdjunog_compiler_barrier();
    lcdjunog_data_barrier();
    uint32_t w = _rx_ring[(uint32_t)_rx_read_seq & (LCDJUNOG_RX_RING_WORDS - 1u)];
    lcdjunog_compiler_barrier();
    lcdjunog_data_barrier();

    // Re-check after reading the cell: if the producer advanced far enough
    // that a DMA write could target or have targeted this slot, the read may
    // be stale or overwritten, so do not deliver it.
    uint64_t p2 = lcdjunog_snapshot_producer(this);
    if (p2 <= _rx_read_seq) {
        return ReadResult::Empty;
    }
    if (p2 - _rx_read_seq > LCDJUNOG_RX_SAFE_WORDS) {
        uint64_t safe_start = p2 - LCDJUNOG_RX_SAFE_WORDS;
        lcdjunog_saturating_add(_rx_words_skipped, safe_start - _rx_read_seq);
        _rx_read_seq = safe_start;
        lcdjunog_saturating_add(_rx_discontinuity_events, 1u);
        return ReadResult::Discontinuity;
    }

    _rx_read_seq++;
    word = w;
    return ReadResult::Word;
}

uint32_t LCDJunoG::discontinuityEvents() const {
    return _rx_discontinuity_events;
}

uint32_t LCDJunoG::wordsSkipped() const {
    return _rx_words_skipped;
}

uint32_t LCDJunoG::dmaRearms() const {
    return _rx_dma_rearms;
}

uint LCDJunoG::pin() {
    return _pin;
}

void LCDJunoG::end()
{
    if (!_begun) {
        return;
    }

    // Keep the DMA IRQ from re-arming this channel while it is being stopped
    // and removed from active_inputs.
    if (lcdjunog_dma_irq_installed) {
        irq_set_enabled(DMA_IRQ_0, false);
    }

    // Stop the PIO state machine
    pio_sm_set_enabled(_pio, _sm, false);

    if (_rx_started) {
        dma_channel_set_irq0_enabled(_dma_chan, false);
        dma_channel_abort(_dma_chan);
        // RP2040-E13 can leave a spurious completion after abort.
        dma_hw->ints0 = 1u << _dma_chan;
        _rx_started = false;
    }

    active_inputs[_dma_chan] = nullptr;

    if (lcdjunog_dma_irq_installed) {
        irq_set_enabled(DMA_IRQ_0, true);
    }

    // Each instance loads its own copy of its PIO program, so it can release
    // its instruction-memory allocation independently of any other instance
    // active on the same PIO block.
    if (_prgm_loaded) {
        if (_cs == 1)
            pio_remove_program(_pio, &LCDJunoG_cs1_program, _prgm_offset);
        else if (_cs == 2)
            pio_remove_program(_pio, &LCDJunoG_cs2_program, _prgm_offset);
        _prgm_loaded = false;
        _prgm_offset = 0;
    }

    // Unclaim the sm
    pio_sm_unclaim(_pio, _sm);

    dma_channel_unclaim(_dma_chan);
    if (_rx_ring_slot < LCDJUNOG_MAX_RX_INSTANCES) {
        lcdjunog_rx_ring_used[_rx_ring_slot] = false;
    }
    _rx_ring_slot = 0xFF;
    _rx_ring = nullptr;
    _begun = false;
}
