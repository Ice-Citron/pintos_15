#include "vm/frame.h"
#include "vm/page.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include <debug.h>

/* Frames in use, in clock order */
static struct list frame_list;

/* Protects frame_list and the pages and pin_cnt of every frame.  Never held
   during I/O. */
static struct lock frame_lock;

/* Stubs so the VM build links.  Replaced by the real frame table. */

/* Sets up the frame table.  Called once at boot. */
void
frame_init (void)
{
    list_init (&frame_list);
    lock_init (&frame_lock);
}


/* Returns a frame for page P, pinned and with P as its only owner or null if
   the user pool is empty or memory runs out. The caller holds P's lock, and
   unpins the frame once P is mapped */
struct frame *
frame_alloc (struct page *p)
{
    void *kpage = palloc_get_page (PAL_USER);
    struct frame *f;

    if (kpage == NULL)
    {
        return NULL;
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

/* Takes page P out of frame F and frees F. The caller holds P's lock and
   has cleared P's mapping and dropped its own pin */
void
frame_release (struct frame *f, struct page *p)
{
    lock_acquire (&frame_lock);
    list_remove (&p->frame_elem);
    p->frame = NULL;
    list_remove (&f->elem);
    lock_release (&frame_lock);

    palloc_free_page (f->kpage);
    free (f);
}

struct frame *
frame_share_find (struct file *file UNUSED, off_t ofs UNUSED,
                  struct page *p UNUSED)
{
  return NULL;
}

void
frame_share_register (struct frame *f UNUSED, struct file *file UNUSED,
                      off_t ofs UNUSED)
{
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