#ifndef MOCK_HARDWARE_IRQ_H
#define MOCK_HARDWARE_IRQ_H

#include <stdbool.h>
#include <stdint.h>

typedef unsigned int uint;

#define DMA_IRQ_0 11
#define PICO_SHARED_IRQ_HANDLER_DEFAULT_ORDER_PRIORITY 0x80u
typedef void (*irq_handler_t)(void);
extern irq_handler_t mock_dma_irq_handler;
extern int mock_irq_enabled;
extern int mock_irq_shared_add_count;
extern int mock_irq_exclusive_count;
extern int mock_irq_disable_count;
void irq_set_exclusive_handler(uint irq, irq_handler_t handler);
void irq_add_shared_handler(uint irq, irq_handler_t handler, uint8_t order_priority);
void irq_set_enabled(uint irq, bool enabled);

#endif
