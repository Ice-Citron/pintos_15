#ifndef USERPROG_SAFEMEM_H
#define USERPROG_SAFEMEM_H

#include <stdbool.h>
#include <stdint.h>
#include "threads/interrupt.h"

bool safemem_is_valid_buf (const void *addr, unsigned size);
bool safemem_is_writable_buf (void *addr, unsigned size);
bool safemem_pin_range (const void *start, const void *end, bool write);
void safemem_unpin_range (const void *start, const void *end);
const char *safemem_pin_string (const char *str);
uint32_t safemem_read_syscall_num (struct intr_frame *f);
uint32_t safemem_read_syscall_arg (struct intr_frame *f, unsigned argnum);

#endif /* userprog/safemem.h */
