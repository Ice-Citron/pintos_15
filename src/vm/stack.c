#include "vm/stack.h"
#include "vm/page.h"

/* Returns true if ADDR is a valid stack access for user stack pointer
   ESP.  It must lie inside the stack limit and no lower than PUSHA can
   reach below ESP. */
bool
stack_is_access (const void *addr, const void *esp)
{
  const uint8_t *a = addr;

  return a >= STACK_BOTTOM 
         && a < (uint8_t *) PHYS_BASE
         && a >= (const uint8_t *) esp - PUSHA_REACH;
}

/* Adds a writable zero page at UPAGE to grow the stack.  The page is
   loaded on first use.  Returns false if there is no memory. */
bool
stack_grow (void *upage)
{
  return page_add_zero (upage, true);
}
