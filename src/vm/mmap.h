#ifndef VM_MMAP_H
#define VM_MMAP_H

#include <list.h>
#include <stddef.h>

struct file;
struct page;

typedef int mapid_t;
#define MAP_FAILED ((mapid_t) -1)

/* One file mapping created by a successful mmap call. */
struct mmap
  {
    mapid_t id;                   /* Returned by mmap, unique per process */
    struct file *file;            /* From file_reopen, closed by munmap */
    void *addr;                   /* User address of the first page */
    size_t page_cnt;              /* Number of pages mapped. */
    struct list_elem elem;        /* Element in one process' mmap_table's maps 
                                     list */
  };

/* All mappings of one process and the next mapid_t to hand out. Only 
   vm/mmap.c reads or changes these fields. */
struct mmap_table
  {
    struct list maps;             /* List of struct mmap, oldest first. */
    mapid_t next_id;              /* Next mapping id to hand out. */
  };

void mmap_table_init (struct mmap_table *table);
mapid_t mmap_map (int fd, void *addr);
void mmap_unmap (mapid_t id);
void mmap_unmap_all (void);
void mmap_write_back (struct page *p, const void *kpage);

#endif /* vm/mmap.h */
