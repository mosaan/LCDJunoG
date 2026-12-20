/*
 * Minimal host-side mock of the RP2040 PIO API used by LCDJunoG.
 */
#ifndef MOCK_HARDWARE_PIO_H
#define MOCK_HARDWARE_PIO_H

#include <stdint.h>
#include <stdbool.h>

typedef unsigned int uint;

/* Write-1-to-clear register model for PIO FDEBUG. */
class MockW1C {
public:
    MockW1C() : bits(0) {}
    MockW1C &operator=(uint32_t v) { bits &= ~v; return *this; }
    operator uint32_t() const { return bits; }
    void set(uint32_t v) { bits |= v; }
private:
    uint32_t bits;
};

typedef struct {
    volatile uint32_t rxf[4];
    MockW1C fdebug;
    volatile uint32_t fstat;
} pio_hw_t;

typedef pio_hw_t *PIO;

extern pio_hw_t mock_pio_hw[2];
#define pio0 (&mock_pio_hw[0])
#define pio1 (&mock_pio_hw[1])

typedef struct {
    uint32_t dummy;
} pio_sm_config;

struct pio_program {
    const uint16_t *instructions;
    uint8_t length;
    int8_t origin;
};

#define PIO_FIFO_JOIN_RX 2u
#define PIO_FSTAT_RXFULL_LSB 0u
#define pio_pins 0u

extern int mock_pio_add_fail;
extern int mock_pio_claim_sm_fail;
extern int mock_pio_program_words[2];
extern int mock_pio_remove_count;
extern int mock_pio_sm_enabled[2][4];
extern int mock_pio_sm_exec_count;
extern bool mock_pio_sm_claimed[2][4];

pio_sm_config pio_get_default_sm_config(void);
void sm_config_set_wrap(pio_sm_config *c, uint wrap_target, uint wrap);
void sm_config_set_in_pins(pio_sm_config *c, uint pin);
void sm_config_set_jmp_pin(pio_sm_config *c, uint pin);
void sm_config_set_in_shift(pio_sm_config *c, bool shift_right, bool autopush, uint push_threshold);
void sm_config_set_fifo_join(pio_sm_config *c, uint join);
bool pio_can_add_program(PIO pio, const struct pio_program *program);
uint pio_add_program(PIO pio, const struct pio_program *program);
void pio_remove_program(PIO pio, const struct pio_program *program, uint offset);
int pio_claim_unused_sm(PIO pio, bool required);
void pio_sm_unclaim(PIO pio, uint sm);
void pio_sm_set_consecutive_pindirs(PIO pio, uint sm, uint pin_base, uint pin_count, bool is_out);
void pio_sm_set_pindirs_with_mask(PIO pio, uint sm, uint pin_values, uint pin_mask);
void pio_gpio_init(PIO pio, uint pin);
void pio_sm_init(PIO pio, uint sm, uint offset, const pio_sm_config *config);
void pio_sm_set_enabled(PIO pio, uint sm, bool enabled);
void pio_sm_restart(PIO pio, uint sm);
void pio_sm_clear_fifos(PIO pio, uint sm);
void pio_sm_exec(PIO pio, uint sm, uint16_t instr);
uint pio_get_dreq(PIO pio, uint sm, bool is_tx);

static inline uint16_t pio_encode_wait_gpio(bool polarity, uint gpio) {
    return (uint16_t)(0x2000u | (polarity ? 0x1000u : 0u) | gpio);
}
static inline uint16_t pio_encode_in(uint src, uint count) {
    return (uint16_t)(0x4000u | (src << 5) | count);
}
static inline uint16_t pio_encode_push(bool if_full, bool block) {
    return (uint16_t)(0x8020u | (if_full ? 0x40u : 0u) | (block ? 0x20u : 0u));
}
static inline uint16_t pio_encode_jmp(uint addr) {
    return (uint16_t)(0x0000u | (addr & 0x1fu));
}

#endif
