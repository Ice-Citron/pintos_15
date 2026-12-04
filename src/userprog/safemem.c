#include "userprog/safemem.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include "userprog/process.h"
#ifdef VM
#include "vm/page.h"
#include "vm/stack.h"
#endif
#include <string.h>

static bool safemem_is_valid_addr (const void *addr);
static bool safemem_is_writable_addr (const void *addr);
static bool safemem_check_pages (const void *addr, unsigned size,
                                 bool writable);
static bool safemem_pin_page (const void *uaddr, bool write);
static void safemem_unpin_page (const void *uaddr);
static uint32_t safemem_read_word (const uint32_t *addr);

/* Returns true if all SIZE bytes starting at ADDR are mapped user memory. */
bool
safemem_is_valid_buf (const void *addr, unsigned size)
{
  return safemem_check_pages (addr, size, false);
}

/* Returns true if all SIZE bytes starting at ADDR are mapped user memory
   that the process may write to, so the kernel can safely fill them. */
bool
safemem_is_writable_buf (void *addr, unsigned size)
{
  return safemem_check_pages (addr, size, true);
}

/* Pins every page from START up to END and returns true.  If a page is
   invalid, or read only when WRITE is true, unpins the pages it already
   pinned and returns false. */
bool
safemem_pin_range (const void *start, const void *end, bool write)
{
  const uint8_t *page;

  if (start == end)
    {
      return true;
    }
  for (page = pg_round_down (start); page < (const uint8_t *) end;
       page += PGSIZE)
    {
      if (!safemem_pin_page (page, write))
        {
          safemem_unpin_range (start, page);
          return false;
        }
    }
  return true;
}

/* Unpins every page from START up to END, previously pinned by
   safemem_pin_range (). */
void
safemem_unpin_range (const void *start, const void *end)
{
  const uint8_t *page;

  for (page = pg_round_down (start); page < (const uint8_t *) end;
       page += PGSIZE)
    {
      safemem_unpin_page (page);
    }
}

/* Pins every page of the string STR.  Returns the address just past its
   null byte, or a null pointer with nothing pinned if a page is invalid. */
const char *
safemem_pin_string (const char *str)
{
  const char *s = str;

  if (!safemem_pin_page (s, false))
    {
      return NULL;
    }
  while (*s != '\0')
    {
      s++;
      if (pg_ofs (s) == 0 && !safemem_pin_page (s, false))
        {
          safemem_unpin_range (str, s);
          return NULL;
        }
    }
  return s + 1;
}

/* Copies the string STR into DEST, which has room for SIZE bytes. A string
   too long for DEST is cut short, and DEST always ends with a null byte. One
   page of STR is pinned at a time so a huge string cannot pin every frame.
   Returns false if a page of STR is invalid */
bool
safemem_copy_string (char *dest, const char *str, size_t size)
{
  size_t copied = 0;

  while (copied < size - 1)
    {
      const char *src = str + copied;
      size_t chunk = PGSIZE - pg_ofs (src);
      const char *null;
      size_t len;

      if (chunk > size - 1 - copied)
        {
          chunk = size - 1 - copied;
        }
      if (!safemem_pin_range (src, src + chunk, false))
        {
          return false;
        }
      /* Not strnlen (), it reads one byte past its limit and that byte can
         be on the next page */
      null = memchr (src, '\0', chunk);
      len = chunk;
      if (null != NULL)
        {
          len = null - src;
        }
      memcpy (dest + copied, src, len);
      safemem_unpin_range (src, src + chunk);
      copied += len;
      if (null != NULL)
        {
          break;
        }
    }
  dest[copied] = '\0';
  return true;
}

/* Returns the number of the system call in F, the word at the user stack
   pointer. Kills the process if it is not in user memory */
uint32_t
safemem_read_syscall_num (struct intr_frame *f)
{
  return safemem_read_word (f->esp);
}

/* Returns argument ARGNUM (counting from 0) of the system call in F.  The
   syscall number is the word at the user stack pointer and the arguments
   are the words above it (PintOS manual, section 4.5.2).  Kills the process
   if the argument is not in user memory. */
uint32_t
safemem_read_syscall_arg (struct intr_frame *f, unsigned argnum)
{
  return safemem_read_word ((uint32_t *) f->esp + 1 + argnum);
}

/* Returns true if ADDR is a user address in a page that is mapped in the
   current process page directory. Under VM the page may be in a file or
   swap, not in a frame. */
static bool
safemem_is_valid_addr (const void *addr)
{
  uint32_t *pd = thread_current ()->process->pagedir;

  if (addr == NULL || !is_user_vaddr (addr))
    {
      return false;
    }
  /* The page is already mapped to current process' page directory. */
  if (pagedir_get_page (pd, addr) != NULL)
    {
      return true;
    }
#ifdef VM
  /* A stack page that does not exist yet is valid too, since page_pin ()
     grows the stack. */
  void *esp = thread_current ()->process->user_esp;
  return page_lookup (addr) != NULL || stack_is_access (addr, esp);
#else
  return false;
#endif
}

/* Returns true if the process may write to the page holding ADDR. ADDR must
   have already have passed safemem_is_valid_addr () */
static bool
safemem_is_writable_addr (const void *addr)
{
  uint32_t *pd = thread_current ()->process->pagedir;
#ifdef VM
  void *esp = thread_current ()->process->user_esp;
  struct page *p = page_lookup (addr);

  if (p != NULL)
    {
      /* Pages in the supplemental page table know their own write permission,
         even before they are loaded. */
      return p->writable;
    }
  if (stack_is_access (addr, esp))
    {
      return true;
    }
#endif
  return pagedir_is_writable (pd, addr);
}

/* Returns true if every page touched by the SIZE bytes starting at ADDR is
   mapped user memory and, if WRITABLE, is writable.  Memory is mapped a
   page at a time, so one address per page is checked. */
static bool
safemem_check_pages (const void *addr, unsigned size, bool writable)
{
  uintptr_t first = (uintptr_t) addr;
  uintptr_t last = first + size - 1;
  uintptr_t page;

  if (size == 0)
    {
      return true;
    }

  /* A buffer that wraps past the top of memory can't be valid. */
  if (last < first)
    {
      return false;
    }

  for (page = (uintptr_t) pg_round_down (addr); page <= last; page += PGSIZE)
    {
      if (!safemem_is_valid_addr ((const void *) page)
          || (writable && !safemem_is_writable_addr ((const void *) page)))
        {
          return false;
        }
    }
  return true;
}

/* Returns the word at user address ADDR, with the page or pages holding it
   pinned while it is read so the kernel cannot page fault. Kills the process
   if the word is not in user memory */
static uint32_t
safemem_read_word (const uint32_t *addr)
{
  const uint8_t *end = (const uint8_t *) addr + sizeof *addr;
  uint32_t word;

  if (!safemem_is_valid_buf (addr, sizeof *addr)
      || !safemem_pin_range (addr, end, false))
    {
      process_exit (PROC_ERR);
    }
  word = *addr;
  safemem_unpin_range (addr, end);
  return word;
}

/* Pins the page holding UADDR so the kernel can touch it without a page
   fault. Returns false if the page is invalid, or read only when WRITE is
   true. Without VM a page never leaves memory so it is only checked */
static bool
safemem_pin_page (const void *uaddr, bool write)
{
#ifdef VM
  return page_pin (uaddr, write);
#else
  return safemem_is_valid_addr (uaddr)
         && (!write || safemem_is_writable_addr (uaddr));
#endif
}

/* Undoes safemem_pin_page (UADDR). */
static void
safemem_unpin_page (const void *uaddr UNUSED)
{
#ifdef VM
  page_unpin (uaddr);
#endif
}
