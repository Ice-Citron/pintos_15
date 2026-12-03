#include "vm/mmap.h"
#include <debug.h>
#include <round.h>
#include <stdio.h>
#include "filesys/file.h"
#include "filesys/off_t.h"
#include "threads/malloc.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "vm/page.h"
#include "vm/stack.h"

static struct mmap *mmap_find (mapid_t id);
static bool mmap_is_range_unmapped (const void *addr, size_t page_cnt);
static void mmap_remove_pages (struct mmap *file_map, size_t page_cnt);
static void mmap_destroy (struct mmap *file_map);

/* Initialises TABLE to hold no mappings. No lock is needed because only the
   owning process use TABLE. */
void
mmap_table_init (struct mmap_table *table)
{
  list_init (&table->maps);
  table->next_id = 0;
}

/* Maps the file open as FD at ADDR, a page for each PGSIZE bytes of it. The
   pages are only loaded when first used. Returns the mapping's id, or
   MAP_FAILED if FD is not an open file, the file is empty, ADDR is null or not
   page aligned, or the pages would overlap a page the process already has or
   reach the stack. A failure leaves nothing behind */
mapid_t
mmap_map (int fd, void *addr)
{
  struct mmap_table *curr_mmap_table = &thread_current ()->process->mmaps;
  struct file *file;
  struct mmap *file_map;
  off_t length;
  size_t page_cnt;
  size_t i;

  file = process_fd_lookup_file (fd);
  if (file == NULL)
    {
      return MAP_FAILED;
    }
  length = file_length (file);
  if (length == 0)
    {
      return MAP_FAILED;
    }
  /* Console input and output are not mappable; also return -1 if ADDR is not
     page-aligned or if ADDR is 0 */
  if (fd == STDIN_FILENO || fd == STDOUT_FILENO || pg_ofs (addr) != 0
      || addr == NULL)
    {
      return MAP_FAILED;
    }
  /* Ensure pages mapped do not overlap any existing set of mapped pages */
  page_cnt = DIV_ROUND_UP (length, PGSIZE);
  if (!mmap_is_range_unmapped (addr, page_cnt))
    {
      return MAP_FAILED;
    }

  file_map = malloc (sizeof *file_map);
  if (file_map == NULL)
    {
      return MAP_FAILED;
    }

  /* Reopen the file so FILE_MAP has its own handle. The user may close FD at
     any time, but this handle (file_map->file) stays open until
     mmap_destroy () closes it */
  file_map->file = file_reopen (file);
  if (file_map->file == NULL)
    {
      free (file_map);
      return MAP_FAILED;
    }
  file_map->addr = addr;
  file_map->page_cnt = page_cnt;

  /* Record each page lazily. If LENGTH (file length) is not a multiple of
     PGSIZE, then some bytes in the final mapped page "stick out" beyond the
     end of the file. Only the first READ_BYTES come from the file, whilst
     page_load zeroes the rest. */
  for (i = 0; i < page_cnt; i++)
    {
      off_t ofs = i * PGSIZE;
      uint8_t *upage = (uint8_t *) addr + ofs;
      uint32_t read_bytes = length - ofs < PGSIZE ? length - ofs : PGSIZE;

      if (!page_add_mmap (upage, file_map->file, ofs, read_bytes))
        {
          mmap_remove_pages (file_map, i);
          file_close (file_map->file);
          free (file_map);
          return MAP_FAILED;
        }
    }

  file_map->id = curr_mmap_table->next_id++;
  list_push_back (&curr_mmap_table->maps, &file_map->elem);
  return file_map->id;
}

/* Removes mapping ID from the current process. Dirty pages are written
   back to the file before their memory is freed. No lock is needed because
   only this process uses its mapping table. */
void
mmap_unmap (mapid_t id)
{
  struct mmap *file_map = mmap_find (id);

  if (file_map != NULL)
    {
      mmap_destroy (file_map);
    }
}

/* Unmaps every mapping of current process, writing dirty pages back to their
   files. Called by process_exit() whenever a process ends. */
void
mmap_unmap_all (void)
{
  struct mmap_table *curr_mmap_table = &thread_current ()->process->mmaps;

  while (!list_empty (&curr_mmap_table->maps))
    {
      struct mmap *file_map = list_entry (list_front (&curr_mmap_table->maps),
                                          struct mmap, elem);
      mmap_destroy (file_map);
    }
}

/* Writes PAGE's data from KPAGE back to its file. Only READ_BYTES are
   written, as the zero tail past the end of the file must be dropped.
   Called by page_remove() on munmap or exit, and by page_unload() when
   eviction picks a dirty mmap page. Both must hold PAGE's lock, so that
   no other thread loads or frees PAGE during the write. */
void
mmap_write_back (struct page *page, const void *kpage)
{
  /* Result not checked. The write only falls short if the file denies
     writes, like a running executable, or the file system cannot get a
     bounce buffer, and then there is nowhere to save the data anyway */
  file_write_at (page->file, kpage, page->read_bytes, page->ofs);
}

/* Returns current process's mapping with ID, or NULL if none. */
static struct mmap *
mmap_find (mapid_t id)
{
  struct mmap_table *curr_mmap_table = &thread_current ()->process->mmaps;
  struct list_elem *e;

  for (e = list_begin (&curr_mmap_table->maps);
       e != list_end (&curr_mmap_table->maps); e = list_next (e))
    {
      struct mmap *m = list_entry (e, struct mmap, elem);

      if (m->id == id)
        {
          return m;
        }
    }
  return NULL;
}

/* Returns true if none of PAGE_CNT pages from ADDR is in the supplemental
   page table, and they all lie in the unmapped gap below the stack space.
   Returns false otherwise. */
static bool
mmap_is_range_unmapped (const void *addr, size_t page_cnt)
{
  const uint8_t *range_start = (uint8_t *) addr;
  const size_t pages_to_stack = (size_t) (STACK_BOTTOM - range_start) / PGSIZE;
  size_t i;

  /* Ensure range of pages are between unmapped gap below the stack space */
  if (range_start >= STACK_BOTTOM || page_cnt > pages_to_stack)
    {
      return false;
    }

  /* Check supplemental page table that none of the pages are already
     mapped. */
  for (i = 0; i < page_cnt; i++)
    {
      if (page_lookup (range_start + i * PGSIZE) != NULL)
        {
          return false;
        }
    }
  return true;
}

/* Removes the first PAGE_CNT pages of FILE_MAP from the supplemental page
   table. page_remove() writes a dirty page back through mmap_write_back(). */
static void
mmap_remove_pages (struct mmap *file_map, size_t page_cnt)
{
  size_t i;

  for (i = 0; i < page_cnt; i++)
    {
      uint8_t *upage = (uint8_t *) file_map->addr + i * PGSIZE;
      struct page *page = page_lookup (upage);

      page_remove (page);
    }
}

/* Unmaps FILE_MAP. Removes its pages, closes its file and free it */
static void
mmap_destroy (struct mmap *file_map)
{
  mmap_remove_pages (file_map, file_map->page_cnt);
  list_remove (&file_map->elem);
  file_close (file_map->file);
  free (file_map);
}
