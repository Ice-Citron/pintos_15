#include "vm/frame.h"
#include "vm/page.h"
#include "filesys/file.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include <debug.h>

/* Times eviction goes round the clock before it gives up. Each time round
   is a sweep for a clean frame then one for any frame not used lately */
#define EVICT_ROUNDS 2

/* Frames in use, in clock order */
static struct list frame_list;

/* Where the next eviction sweep starts, or null for the front of the list */
static struct list_elem *clock_hand;

/* Protects frame_list, clock_hand, share_table and the pages, pin_cnt and
   evicting of every frame. Never held during I/O or while waiting for a
   page lock */
static struct lock frame_lock;

/* Frames holding a shared page keyed by file and offset. Mapped file pages
   and read only code are kept apart */
static struct hash share_table;

static unsigned frame_share_hash (const struct hash_elem *e, void *aux);
static bool frame_share_less (const struct hash_elem *a,
                              const struct hash_elem *b, void *aux);
static bool frame_try_lock_owners (struct frame *f);
static struct frame *frame_choose (bool second_pass);
static struct frame *frame_evict (struct page *p);

/* Sets up the frame table.  Called once at boot, once malloc works. */
void
frame_init (void)
{
  list_init (&frame_list);
  clock_hand = NULL;
  lock_init (&frame_lock);
  if (!hash_init (&share_table, frame_share_hash, frame_share_less, NULL))
    {
      PANIC ("Unable to initialise the frame share table.");
    }
}

/* Hashes the file and page number the frame holding E is shared under. The
   page number is hashed since the low bits of the offset are always zero */
static unsigned
frame_share_hash (const struct hash_elem *e, void *aux UNUSED)
{
  const struct frame *f = hash_entry (e, struct frame, share_elem);

  return file_hash (f->share_file) ^ hash_int (f->share_ofs / PGSIZE);
}

/* Returns true if the frame holding A is shared under an earlier file than
   the frame holding B or under the same file at an earlier offset. Files
   are ordered by their inodes. Code comes before a mapped page at the same
   offset */
static bool
frame_share_less (const struct hash_elem *a, const struct hash_elem *b,
                  void *aux UNUSED)
{
  const struct frame *fa = hash_entry (a, struct frame, share_elem);
  const struct frame *fb = hash_entry (b, struct frame, share_elem);

  if (!file_compare (fa->share_file, fb->share_file))
    {
      return file_less (fa->share_file, fb->share_file);
    }
  if (fa->share_ofs != fb->share_ofs)
    {
      return fa->share_ofs < fb->share_ofs;
    }
  return fa->share_mmap < fb->share_mmap;
}

/* Returns a frame for page P pinned and with P as its only owner, evicting a
   page if the user pool is empty or null if memory runs out. The caller
   holds P's lock, and unpins the frame once P is mapped */
struct frame *
frame_alloc (struct page *p)
{
  void *kpage = palloc_get_page (PAL_USER);
  struct frame *f;

  if (kpage == NULL)
    {
      return frame_evict (p);
    }

  f = malloc (sizeof *f);
  if (f == NULL)
    {
      palloc_free_page (kpage);
      return NULL;
    }
  f->kpage = kpage;
  list_init (&f->pages);
  list_push_back (&f->pages, &p->frame_elem);
  f->pin_cnt = 1;
  f->evicting = false;
  f->share_file = NULL;
  list_elem_init (&f->elem);
  hash_elem_init (&f->share_elem);
  p->frame = f;

  lock_acquire (&frame_lock);
  list_push_back (&frame_list, &f->elem);
  lock_release (&frame_lock);
  return f;
}

/* Takes page P out of frame F and frees F if no page is left in it. The
   caller holds P's lock and has cleared P's mapping and dropped its own
   pin */
void
frame_release (struct frame *f, struct page *p)
{
  bool unused;

  lock_acquire (&frame_lock);
  list_remove (&p->frame_elem);
  p->frame = NULL;
  unused = list_empty (&f->pages);
  if (unused)
    {
      if (clock_hand == &f->elem)
        {
          clock_hand = list_next (&f->elem);
          if (clock_hand == list_end (&frame_list))
            {
              clock_hand = NULL;
            }
        }
      list_remove (&f->elem);
      if (f->share_file != NULL)
        {
          hash_delete (&share_table, &f->share_elem);
        }
    }
  else if (f->share_file != NULL)
    {
      /* P's file may be closed while other pages still map F so key F under
         the file of one that stays. It has the same inode */
      f->share_file = list_entry (list_front (&f->pages), struct page,
                                  frame_elem)->file;
    }
  lock_release (&frame_lock);

  if (unused)
    {
      palloc_free_page (f->kpage);
      free (f);
    }
}

/* Returns the frame already holding the page of FILE at offset OFS, pinned
   and with P added to its pages or null if there is none. MMAP is true for a
   mapped page and false for read only code. The caller holds P's lock and
   unpins the frame once P is mapped */
struct frame *
frame_share_find (struct file *file, off_t ofs, bool mmap, struct page *p)
{
  struct frame probe;
  struct frame *f = NULL;
  struct hash_elem *e;

  probe.share_file = file;
  probe.share_ofs = ofs;
  probe.share_mmap = mmap;

  lock_acquire (&frame_lock);
  e = hash_find (&share_table, &probe.share_elem);
  if (e != NULL)
    {
      f = hash_entry (e, struct frame, share_elem);
      list_push_back (&f->pages, &p->frame_elem);
      f->pin_cnt++;
      p->frame = f;
    }
  lock_release (&frame_lock);
  return f;
}

/* Records that F holds the page of FILE at offset OFS so that other processes
   can share it. MMAP is true for a mapped page and false for read only code.
   F stays unshared if another frame was recorded for that page first. The
   caller holds the lock of F's page */
void
frame_share_register (struct frame *f, struct file *file, off_t ofs,
                      bool mmap)
{
  lock_acquire (&frame_lock);
  f->share_file = file;
  f->share_ofs = ofs;
  f->share_mmap = mmap;
  if (hash_insert (&share_table, &f->share_elem) != NULL)
    {
      f->share_file = NULL;
    }
  lock_release (&frame_lock);
}

/* Keeps F from being evicted until it is unpinned */
void
frame_pin (struct frame *f)
{
  lock_acquire (&frame_lock);
  f->pin_cnt++;
  lock_release (&frame_lock);
}

/* Lets F be evicted again once every pin on it is dropped */
void
frame_unpin (struct frame *f)
{
  lock_acquire (&frame_lock);
  f->pin_cnt--;
  lock_release (&frame_lock);
}

/* Takes the lock of every page in F without waiting. returns true if it holds
   them all or false, holding none, if one was already taken. The caller
   holds frame_lock. */
static bool
frame_try_lock_owners (struct frame *f)
{
  struct list_elem *e;

  for (e = list_begin (&f->pages); e != list_end (&f->pages);
       e = list_next (e))
    {
      struct page *p = list_entry (e, struct page, frame_elem);

      if (!lock_try_acquire (&p->lock))
        {
          /* Let go of the locks taken so far */
          while (e != list_begin (&f->pages))
            {
              e = list_prev (e);
              lock_release (&list_entry (e, struct page, frame_elem)->lock);
            }
          return false;
        }
    }
  return true;
}

/* Sweeps the clock once and returns the first frame that will do with the
   lock of every page in it held or null if none will. A frame will not do
   if it is pinned, being evicted, used lately or has a page lock taken. The
   first sweep also skips dirty frames as evicting one costs a write. The
   second takes them, and clears the accessed bits it passes so that a frame
   not used since the last sweep goes next. Bits are read from every page in
   a shared frame. The caller holds frame_lock */
static struct frame *
frame_choose (bool second_pass)
{
  struct list_elem *e = clock_hand != NULL ? clock_hand
                                           : list_begin (&frame_list);
  size_t cnt;

  for (cnt = list_size (&frame_list); cnt > 0; cnt--)
    {
      struct frame *f = list_entry (e, struct frame, elem);
      struct list_elem *o;
      bool accessed = false;
      bool dirty = false;

      /* Move the hand on, wrapping round to the front of the list */
      e = list_next (e);
      if (e == list_end (&frame_list))
        {
          e = list_begin (&frame_list);
        }
      clock_hand = e;

      if (f->pin_cnt > 0 || f->evicting)
        {
          continue;
        }
      for (o = list_begin (&f->pages); o != list_end (&f->pages);
           o = list_next (o))
        {
          struct page *p = list_entry (o, struct page, frame_elem);

          if (pagedir_is_accessed (p->pagedir, p->upage))
            {
              accessed = true;
              if (second_pass)
                {
                  pagedir_set_accessed (p->pagedir, p->upage, false);
                }
            }
          dirty |= pagedir_is_dirty (p->pagedir, p->upage);
        }
      if (!accessed && (second_pass || !dirty) && frame_try_lock_owners (f))
        {
          return f;
        }
    }
  return NULL;
}

/* Evicts the pages of the frame the clock picks and returns it pinned with
   page P as its only owner. Panics if every frame is pinned or busy. The
   caller holds P's lock, not frame_lock */
static struct frame *
frame_evict (struct page *p)
{
  struct frame *f = NULL;
  struct list_elem *e, *next;
  int round;

  /* Pick a frame, clean ones first */
  lock_acquire (&frame_lock);
  for (round = 0; f == NULL && round < EVICT_ROUNDS; round++)
    {
      f = frame_choose (false);
      if (f == NULL)
        {
          f = frame_choose (true);
        }
    }
  if (f == NULL)
    {
      PANIC ("Out of frames: every user frame is pinned or busy");
    }

  /* Stop others sharing or picking it. Its pages are all locked so the
     files in the share table are still open */
  f->evicting = true;
  if (f->share_file != NULL)
    {
      hash_delete (&share_table, &f->share_elem);
      f->share_file = NULL;
    }
  lock_release (&frame_lock);

  /* Save each page and take it out of the frame. Read the next owner before
     unlocking this one, which may then be freed */
  for (e = list_begin (&f->pages); e != list_end (&f->pages); e = next)
    {
      struct page *owner = list_entry (e, struct page, frame_elem);

      next = list_next (e);
      page_unload (owner);
      owner->frame = NULL;
      list_remove (e);
      lock_release (&owner->lock);
    }

  /* Give the frame to P before anyone else can pick it */
  lock_acquire (&frame_lock);
  list_push_back (&f->pages, &p->frame_elem);
  p->frame = f;
  f->pin_cnt = 1;
  f->evicting = false;
  lock_release (&frame_lock);
  return f;
}
