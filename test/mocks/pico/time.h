#ifndef MOCK_PICO_TIME_H
#define MOCK_PICO_TIME_H

#include <stdint.h>

static inline uint32_t to_ms_since_boot(uint64_t t) { return (uint32_t)t; }

#endif
