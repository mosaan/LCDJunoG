/*
 * Copyright (c) 2022 Eddi De Pieri
 * Most code borrowed by Pico-DMX by Jostein Løwer 
 *
 * SPDX-License-Identifier: BSD-3-Clause
 * 
 * Description: 
 * Roland Juno G LCD Emulator
 */

#ifndef LCD_JUNOG_H
#define LCD_JUNOG_H

#if defined(ARDUINO_ARCH_MBED)
  #include <dma.h>
  #include <pio.h>
#else
  #ifdef ARDUINO
    #include <Arduino.h>
  #endif
  #include "hardware/dma.h"
  #include "hardware/pio.h"
#endif

// Receive ring owned by LCDJunoG. 2048 words = 8192 bytes per CS instance.
// The RP2040 DMA write address wraps on an 8192-byte boundary, so the ring
// storage must be 8192-byte aligned and the size must be a power of two.
// Storage lives in a separate aligned pool (not inside LCDJunoG) so that the
// per-instance alignment padding does not double the RAM footprint.
#define LCDJUNOG_RX_RING_WORDS 2048u
#define LCDJUNOG_RX_RING_BYTES (LCDJUNOG_RX_RING_WORDS * 4u)
#define LCDJUNOG_RX_RING_SIZE_BITS 13u
// Target builds require full DMA-wrap alignment. Host mock tests on PE/COFF
// toolchains may override this because their linker caps static object
// alignment at 4 KiB; firmware builds never define this override.
#ifndef LCDJUNOG_RX_RING_ALIGN
#define LCDJUNOG_RX_RING_ALIGN LCDJUNOG_RX_RING_BYTES
#endif
// One long DMA transfer count; it is re-armed (without touching PIO or the
// ring write address) only when this many words have been transferred.
#define LCDJUNOG_RX_DMA_MAX_TRANSFERS 0xFFFFFFFFu

class LCDJunoG
{
public:
    enum class ReadResult
    {
        Empty,
        Word,
        Discontinuity
    };

    /*
    private properties that are declared public so the interrupt handler has access
    */
    // Ring written directly by the RX DMA channel; read by readNext() only.
    // Points into the 8192-byte-aligned static pool in LCDJunoG.cpp.
    volatile uint32_t *_rx_ring = nullptr;
    volatile uint _rx_ring_slot = 0xFF;

    volatile PIO _pio;
    volatile uint _sm;
    volatile uint _dma_chan;
    volatile uint _cs;
    volatile bool _prgm_loaded = false;
    volatile uint _prgm_offset = 0;
    volatile bool _begun = false;
    volatile bool _rx_started = false;
    uint _pin = 0;

    // Seqlock-protected DMA epoch so the CPU can derive a monotonic 64-bit
    // producer sequence number from the live DMA transfer counter.
    volatile uint32_t _rx_epoch_seq = 0;
    volatile uint64_t _rx_epoch_base = 0;
    uint64_t _rx_read_seq = 0;

    // Diagnostics. "events" counts discontinuity notifications; "skipped"
    // counts received words that were still buffered when a resync discarded
    // them. It is not a count of words missing at the source, which cannot be
    // known exactly when the PIO FIFO stalls.
    uint32_t _rx_discontinuity_events = 0;
    uint32_t _rx_words_skipped = 0;
    volatile uint32_t _rx_dma_rearms = 0;

    /*
        All different return codes for the DMX class. Only the SUCCESS
        Return code guarantees that the DMX output instance was properly configured
        and is ready to run
    */
    enum return_code
    {
        SUCCESS = 0,

        // There were no available state machines left in the
        // pio instance.
        ERR_NO_SM_AVAILABLE = -1,

        // There is not enough program memory left in the PIO to fit
        // The DMX PIO program
        ERR_INSUFFICIENT_PRGM_MEM = -2,

        // Invalid pin/chip-select argument, or the instance was already begun.
        ERR_INVALID_ARGUMENT = -3,

        // No free DMA channel was available, or its slot could not be used.
        ERR_NO_DMA_CHANNEL = -4,

        // Both static RX ring slots are already in use.
        ERR_NO_RX_BUFFER = -5
    };

    /*
       Starts a new DMX input instance. 
       
       Param: pin
       Any valid GPIO pin on the Pico

       Param: pio
       defaults to pio0. pio0 can run up to 3
       DMX input instances. If you really need more, you can
       run 3 more on pio1  

       Param: cs
       The chip number (1 or 2).
    */

    return_code begin(uint pin, PIO pio = pio0, uint cs = 1);

    /*
       Start continuous background reception into the LCDJunoG-owned ring.
       Call once after begin() succeeds. PIO resources are reset only here
       (initialization), never on DMA wrap/restart.
    */
    void read_async();

    /*
       Consume one received word for this CS in order.
       Returns Word with word filled, Empty if no word is ready, or
       Discontinuity before the next safe word if a receive gap/overwrite was
       detected. On Discontinuity no word is consumed and word is untouched.
    */
    ReadResult readNext(uint32_t &word);

    // Diagnostic counters (saturating at UINT32_MAX).
    uint32_t discontinuityEvents() const;
    uint32_t wordsSkipped() const;
    uint32_t dmaRearms() const;

    /*
        Get the pin this instance is listening on
    */
    uint pin();

    /*
        De-inits the DMX input instance. Releases PIO resources. 
        The instance can safely be destroyed after this method is called
    */
    void end();
};

#endif
