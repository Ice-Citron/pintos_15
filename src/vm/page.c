#include "vm/page.h"
#include <bitmap.h>
#include <debug.h>
#include <string.h>
#include "devices/swap.h"
#include "filesys/file.h"
#include "threads/malloc.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include "userprog/process.h"
#include "vm/frame.h"
#include "vm/mmap.h"
#include "vm/stack.h"

static unsigned page_hash (const struct hash_elem *e, void *aux);
static bool page_less (const struct hash_elem *a, const struct hash_elem *b,
                       void *aux);
static void page_discard (struct hash_elem *e, void *aux);
static void page_free_data (struct page *p);
static struct page *page_create (void *upage, enum page_kind kind,
                                 bool writable);
static struct frame *page_map_frame (struct page *p);
static bool page_read (struct page *p, void *kpage);
static struct page *page_for_access (const void *uaddr, bool write,
                                     const void *esp);

/* Hashes the page holding E by its page number.  The low bits of a page
   address are always zero, so the page number spreads better. */
static unsigned
page_hash (const struct hash_elem *e, void *aux UNUSED)
{
  return hash_int (pg_no (hash_entry (e, struct page, elem)->upage));
}

/* Returns true if the page holding A has a lower address than the one
   holding B. */
static bool
page_less (const struct hash_elem *a, const struct hash_elem *b,
           void *aux UNUSED)
{
  return hash_entry (a, struct page, elem)->upage
         < hash_entry (b, struct page, elem)->upage;
}

/* Initialises SUPP_PAGE_TABLE as an empty supplemental page table.  Returns
   false if there is no memory for it. */
bool
page_table_init (struct hash *supp_page_table)
{
  return hash_init (supp_page_table, page_hash, page_less, NULL);
}

/* Frees every page in SUPP_PAGE_TABLE, with its frame or swap slot, then
   SUPP_PAGE_TABLE itself. Nothing is saved, because the process is exiting. */
void
page_table_destroy (struct hash *supp_page_table)
{
  hash_destroy (supp_page_table, page_discard);
}

/* Frees the page holding E and whatever holds its data.  Taking the page's
   lock first waits for any eviction of it to finish. */
static void
page_discard (struct hash_elem *e, void *aux UNUSED)
{
  struct page *p = hash_entry (e, struct page, elem);

  lock_acquire (&p->lock);
  page_free_data (p);
  lock_release (&p->lock);
  free (p);
}

/* Frees the frame or swap slot holding P's data without saving it.  The
   caller holds P's lock. */
static void
page_free_data (struct page *p)
{
  if (p->frame != NULL)
    {
      pagedir_clear_page (p->pagedir, p->upage);
      frame_release (p->frame, p);
    }
  else if (p->kind == PAGE_SWAP)
    {
      swap_drop (p->swap_slot);
    }
}

/* Returns the current process's page containing UADDR, or a null pointer
   if it has none. */
struct page *
page_lookup (const void *uaddr)
{
  struct page probe;
  struct hash_elem *e;

  probe.upage = pg_round_down (uaddr);
  e = hash_find (&thread_current ()->process->supp_page_table, &probe.elem);
  if (e == NULL)
    {
      return NULL;
    }
  return hash_entry (e, struct page, elem);
}

/* Adds a page of KIND at UPAGE to the current process's page table, not yet
   in a frame.  Returns the page, or a null pointer if there is no memory
   or UPAGE already has a page. */
static struct page *
page_create (void *upage, enum page_kind kind, bool writable)
{
  struct page *p;
  struct hash_elem *existing_elem;

  ASSERT (pg_ofs (upage) == 0);

  p = malloc (sizeof *p);
  if (p == NULL)
    {
      return NULL;
    }
  p->upage = upage;
  p->pagedir = thread_current ()->process->pagedir;
  p->writable = writable;
  p->kind = kind;
  p->file = NULL;
  p->ofs = 0;
  p->read_bytes = 0;
  p->swap_slot = 0;
  p->frame = NULL;
  lock_init (&p->lock);

  /* hash_insert returns the old entry if UPAGE is already mapped. */
  existing_elem = hash_insert (&thread_current ()->process->supp_page_table,
                               &p->elem);
  if (existing_elem != NULL)
    {
      free (p);
      return NULL;
    }
  return p;
}

/* Adds an all-zero page at UPAGE.  Returns false on failure. */
bool
page_add_zero (void *upage, bool writable)
{
  return page_create (upage, PAGE_ZERO, writable) != NULL;
}

/* Adds a page at UPAGE whose first READ_BYTES come from FILE at offset OFS
   and the rest are zero.  A page with nothing to read is made a zero page,
   so it is never read from disk.  Returns false on failure. */
bool
page_add_file (void *upage, struct file *file, off_t ofs,
               uint32_t read_bytes, bool writable)
{
  struct page *p;

  ASSERT (read_bytes <= PGSIZE);

  if (read_bytes == 0)
    {
      return page_add_zero (upage, writable);
    }
  p = page_create (upage, PAGE_FILE, writable);
  if (p == NULL)
    {
      return false;
    }
  p->file = file;
  p->ofs = ofs;
  p->read_bytes = read_bytes;
  return true;
}

/* Adds a writable page at UPAGE mapped to READ_BYTES of FILE at offset OFS.
   Returns false on failure. */
bool
page_add_mmap (void *upage, struct file *file, off_t ofs,
               uint32_t read_bytes)
{
  struct page *p;

  ASSERT (read_bytes <= PGSIZE);

  p = page_create (upage, PAGE_MMAP, true);
  if (p == NULL)
    {
      return false;
    }
  p->file = file;
  p->ofs = ofs;
  p->read_bytes = read_bytes;
  return true;
}

/* Makes sure P is in a frame and mapped, loading it if it is not.  If PIN,
   the frame stays pinned until page_unpin ().  Returns false if there is
   no frame or P cannot be read. */
bool
page_load (struct page *p, bool pin)
{
  struct frame *f;

  lock_acquire (&p->lock);
  f = p->frame;
  if (f != NULL)
    {
      /* Already in memory, as when a syscall pins a loaded buffer. */
      if (pin)
        {
          frame_pin (f);
        }
    }
  else
    {
      f = page_map_frame (p);
      if (f != NULL)
        {
          /* Its swap slot is now free, so eviction must write it out. */
          if (p->kind == PAGE_SWAP)
            {
              pagedir_set_dirty (p->pagedir, p->upage, true);
            }
          if (!pin)
            {
              frame_unpin (f);
            }
        }
    }
  lock_release (&p->lock);
  return f != NULL;
}

/* Maps P to a pinned frame holding its data, reusing another process's
   frame if P is read only code or a mapped file.  Returns the frame, or a
   null pointer on failure.  P's lock must be held. */
static struct frame *
page_map_frame (struct page *p)
{
  bool mmap = p->kind == PAGE_MMAP;
  bool shareable = mmap || (p->kind == PAGE_FILE && !p->writable);
  struct frame *f = NULL;
  bool fresh;

  if (shareable)
    {
      f = frame_share_find (p->file, p->ofs, mmap, p);
    }
  fresh = f == NULL;
  if (fresh)
    {
      f = frame_alloc (p);
      if (f == NULL)
        {
          return NULL;
        }
    }

  /* Mapped before it is read, so a failed mapping cannot lose a swap
     slot's data.  Only this thread runs in P's pagedir. */
  if (pagedir_set_page (p->pagedir, p->upage, f->kpage, p->writable)
      && (!fresh || page_read (p, f->kpage)))
    {
      if (fresh && shareable)
        {
          frame_share_register (f, p->file, p->ofs, mmap);
        }
      return f;
    }

  pagedir_clear_page (p->pagedir, p->upage);
  frame_unpin (f);
  frame_release (f, p);
  return NULL;
}

/* Fills KPAGE with P's data.  Returns false if the file read comes up
   short. */
static bool
page_read (struct page *p, void *kpage)
{
  switch (p->kind)
    {
    case PAGE_ZERO:
      memset (kpage, 0, PGSIZE);
      return true;
    case PAGE_FILE:
    case PAGE_MMAP:
      if (file_read_at (p->file, kpage, p->read_bytes, p->ofs)
          != (off_t) p->read_bytes)
        {
          return false;
        }
      memset ((uint8_t *) kpage + p->read_bytes, 0, PGSIZE - p->read_bytes);
      return true;
    case PAGE_SWAP:
      swap_in (kpage, p->swap_slot);
      return true;
    }
  NOT_REACHED ();
}

/* Returns the current process's page for an access to UADDR, growing the
   stack first if UADDR is a stack access, where ESP is the user stack
   pointer.  Returns a null pointer if the access is invalid. */
static struct page *
page_for_access (const void *uaddr, bool write, const void *esp)
{
  struct page *p;

  if (!is_user_vaddr (uaddr))
    {
      return NULL;
    }
  p = page_lookup (uaddr);
  if (p == NULL
      && stack_is_access (uaddr, esp)
      && stack_grow (pg_round_down (uaddr)))
    {
      p = page_lookup (uaddr);
    }
  if (p == NULL || (write && !p->writable))
    {
      return NULL;
    }
  return p;
}

/* Handles a user page fault at FAULT_ADDR, where ESP is the user stack
   pointer.  Loads the page, growing the stack first if needed.  Returns
   false if the access is invalid and the process must be killed. */
bool
page_fault_handle (void *fault_addr, bool write, void *esp)
{
  struct page *p = page_for_access (fault_addr, write, esp);

  return p != NULL && page_load (p, false);
}

/* Loads the page holding UADDR and pins it, so a syscall can use it without
   faulting.  Fails if UADDR is invalid, or read-only and WRITE is true. */
bool
page_pin (const void *uaddr, bool write)
{
  struct page *p = page_for_access (uaddr, write,
                                    thread_current ()->process->user_esp);

  return p != NULL && page_load (p, true);
}

/* Unpins the page holding UADDR, pinned by page_pin (). */
void
page_unpin (const void *uaddr)
{
  struct page *p = page_lookup (uaddr);

  ASSERT (p != NULL && p->frame != NULL);
  frame_unpin (p->frame);
}

/* Saves P so that its frame can be reused.  A dirty mmap page is written
   back to its file and any other dirty page goes to swap.  A clean page is
   not saved, since it can be read again.  The caller holds P's lock, and
   clears P's frame afterwards. */
void
page_unload (struct page *p)
{
  void *kpage = p->frame->kpage;
  size_t slot;

  /* Unmapped first, so the owner cannot write while the page is saved.  The
     dirty bit survives the clear. */
  pagedir_clear_page (p->pagedir, p->upage);
  if (!pagedir_is_dirty (p->pagedir, p->upage))
    {
      return;
    }

  if (p->kind == PAGE_MMAP)
    {
      mmap_write_back (p, kpage);
    }
  else
    {
      slot = swap_out (kpage);
      if (slot == BITMAP_ERROR)
        {
          PANIC ("Out of swap space");
        }
      p->kind = PAGE_SWAP;
      p->swap_slot = slot;
    }
}

/* Removes P from the current process's page table and frees it.  A dirty
   mmap page is written back first.  Used by munmap. */
void
page_remove (struct page *p)
{
  lock_acquire (&p->lock);
  /* Only a mapped file outlives the page, so only it is saved. */
  if (p->frame != NULL && p->kind == PAGE_MMAP)
    {
      page_unload (p);
    }
  page_free_data (p);
  hash_delete (&thread_current ()->process->supp_page_table, &p->elem);
  lock_release (&p->lock);
  free (p);
}
