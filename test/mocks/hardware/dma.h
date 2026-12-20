/*
 * Minimal host-side mock of the RP2040 DMA API used by LCDJunoG.
 * The test binary implements the functions and inspects the mock state.
 */
#ifndef MOCK_HARDWARE_DMA_H
#define MOCK_HARDWARE_DMA_H

#include <stdint.h>
#include <stdbool.h>

typedef unsigned int uint;

#define NUM_DMA_CHANNELS_MOCK 12
#define DMA_SIZE_32 2u
#define DMA_CH0_CTRL_TRIG_HIGH_PRIORITY_BITS 0x00000002u

typedef struct {
    volatile uint32_t read_addr;
    volatile uint32_t write_addr;
    volatile uint32_t transfer_count;
    volatile uint32_t ctrl_trig;
    volatile uint32_t al1_transfer_count_trig;
} dma_channel_hw_t;

/* Write-1-to-clear register model for DMA INTS0. */
class MockDmaInts0 {
public:
    MockDmaInts0() : bits(0) {}
    MockDmaInts0 &operator=(uint32_t v) { bits &= ~v; return *this; }
    MockDmaInts0 &operator|=(uint32_t v) { bits |= v; return *this; }
    operator uint32_t() const { return bits; }
private:
    uint32_t bits;
};

typedef struct {
    dma_channel_hw_t ch[NUM_DMA_CHANNELS_MOCK];
    MockDmaInts0 ints0;
    volatile uint32_t inte0;
    volatile uint32_t abort;
} dma_hw_t;

typedef struct {
    uint32_t ctrl;
} dma_channel_config;

extern dma_hw_t mock_dma_hw;
#define dma_hw (&mock_dma_hw)

extern dma_channel_config mock_dma_saved_cfg[NUM_DMA_CHANNELS_MOCK];
extern uintptr_t mock_dma_write_addr[NUM_DMA_CHANNELS_MOCK];
extern int mock_dma_claim_fail;
extern int mock_dma_unclaim_count;
extern int mock_dma_abort_count;
extern int mock_dma_trigger_count;

dma_channel_config dma_channel_get_default_config(uint channel);
void channel_config_set_transfer_data_size(dma_channel_config *c, uint32_t size);
void channel_config_set_read_increment(dma_channel_config *c, bool incr);
void channel_config_set_write_increment(dma_channel_config *c, bool incr);
void channel_config_set_dreq(dma_channel_config *c, uint dreq);
void channel_config_set_ring(dma_channel_config *c, bool write, uint size_bits);
void dma_channel_configure(uint channel, const dma_channel_config *config,
                           volatile void *write_addr, const volatile void *read_addr,
                           uint32_t transfer_count, bool trigger);
void dma_channel_set_trans_count(uint channel, uint32_t trans_count, bool trigger);
void dma_channel_set_irq0_enabled(uint channel, bool enabled);
int dma_claim_unused_channel(bool required);
void dma_channel_unclaim(uint channel);
void dma_channel_abort(uint channel);

#endif
