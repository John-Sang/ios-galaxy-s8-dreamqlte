/* Screen diagnostics through bootstrap TTBR0 and the final kernel TTBR1. */
#ifndef _ARM64_SWEET_EARLY_H_
#define _ARM64_SWEET_EARLY_H_

#include <pexpert/arm64/board_config.h>
#include <stdarg.h>
#include <stdint.h>

#if defined(SWEET)
void sweet_early_mark(unsigned int stage, const char *label);
void sweet_early_checkpoint(unsigned int code);
void sweet_early_checkpoint_final(unsigned int code);
void sweet_early_putc(char c);
void sweet_early_panic(const char *fmt, va_list *args);
void sweet_early_relocate(uint64_t base);
void sweet_early_disable(void);
#if defined(DREAMQLTE)
void sweet_probe_block(unsigned int slot, uint32_t color);
#else
static inline void sweet_probe_block(unsigned int slot, uint32_t color) { (void)slot; (void)color; }
#endif
#else
static inline void sweet_early_mark(unsigned int stage, const char *label)
{
	(void)stage;
	(void)label;
}
static inline void sweet_early_checkpoint(unsigned int code)
{
	(void)code;
}
static inline void sweet_early_checkpoint_final(unsigned int code)
{
	(void)code;
}
static inline void sweet_early_disable(void) {}
#endif

#endif
