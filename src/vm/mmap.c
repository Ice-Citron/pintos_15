#include "vm/mmap.h"
#include <debug.h>

/* Initialises TABLE to hold no mappings. No lock is needed because only the
   owning process use TABLE. */
void
mmap_table_init (struct mmap_table *table UNUSED)
{
  list_init (&table->maps);
  table->next_id = 0;
}

mapid_t
mmap_map (int fd UNUSED, void *addr UNUSED)
{
  return MAP_FAILED;
}

void
mmap_unmap (mapid_t id UNUSED)
{
}

void
mmap_unmap_all (void)
{
}

void
mmap_write_back (struct page *p UNUSED, const void *kpage UNUSED)
{
}