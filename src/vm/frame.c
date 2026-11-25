#include "vm/frame.h"
#include "vm/page.h"
#include "filesys/file.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/vaddr.h"
#include <debug.h>

/* Frames in use, in clock order */
static struct list frame_list;

/* Protects frame_list, share_table and the pages and pin_cnt of every
   frame. Never held during I/O. */
static struct lock frame_lock;

/* Frames holding a shared read only page keyed by file and offset */
static struct hash share_table;

static unsigned share_hash (const struct hash_elem *e, void *aux);
static bool share_less (const struct hash_elem *a, const struct hash_elem *b,
                        void *aux);

/* Sets up the frame table.  Called once at boot, once malloc works. */
void
frame_init (void)
{
    list_init (&frame_list);
    lock_init (&frame_lock);
    if (!hash_init (&share_table, share_hash, share_less, NULL))
    {
        PANIC ("Unable to initialise the frame share table.");
    }
}

/* Hashes the file and page number the frame holding E is shared under. The
   page number is hashed since the low bits of the offset are always zero */
static unsigned
share_hash (const struct hash_elem *e, void *aux UNUSED)
{
    const struct frame *f = hash_entry (e, struct frame, share_elem);

    return file_hash (f->share_file) ^ hash_int (f->share_ofs / PGSIZE);
}

/* Returns true if the frame holding A is shared under an earlier file than
   the frame holding B or under the same file at an earlier offset. Files
   are ordered by their inodes. */
static bool
share_less (const struct hash_elem *a, const struct hash_elem *b,
            void *aux UNUSED)
{
    const struct frame *fa = hash_entry (a, struct frame, share_elem);
    const struct frame *fb = hash_entry (b, struct frame, share_elem);

    if (!file_compare (fa->share_file, fb->share_file))
    {
        return file_less (fa->share_file, fb->share_file);
    }
    return fa->share_ofs < fb->share_ofs;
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

/* Returns the frame already holding the read only page of FILE at offset OFS,
   pinned and with P added to its pages or null if there is none. The caller
   holds P's lock and unpins the frame once P is mapped */
struct frame *
frame_share_find (struct file *file, off_t ofs, struct page *p)
{
    struct frame probe;
    struct frame *f = NULL;
    struct hash_elem *e;

    probe.share_file = file;
    probe.share_ofs = ofs;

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

/* Records that F holds the read only page of FILE at offset OFS so that other
   processes can share it. F stays unshared if another frame was recorded for
   that page first. The caller holds the lock of F's page */
void
frame_share_register (struct frame *f, struct file *file, off_t ofs)
{
    lock_acquire (&frame_lock);
    f->share_file = file;
    f->share_ofs = ofs;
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