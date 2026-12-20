#ifndef MOCK_HARDWARE_IRQ_H
#define MOCK_HARDWARE_IRQ_H

#include <stdbool.h>
#include <stdint.h>

typedef unsigned int uint;

#define DMA_IRQ_0 11
typedef void (*irq_handler_t)(void);
extern irq_handler_t mock_dma_irq_handler;
extern int mock_irq_enabled;
void irq_set_exclusive_handler(uint irq, irq_handler_t handler);
void irq_set_enabled(uint irq, bool enabled);

#endif
