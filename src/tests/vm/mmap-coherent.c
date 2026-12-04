/* Maps the same file twice, writes through one mapping and checks that the
   other mapping sees the change */

#include <syscall.h>
#include "tests/lib.h"
#include "tests/main.h"

void
test_main (void)
{
  char *actual[2] = {(char *) 0x10000000, (char *) 0x20000000};
  size_t i;
  int handle[2];
  char old;

  for (i = 0; i < 2; i++)
    {
      CHECK ((handle[i] = open ("sample.txt")) > 1,
             "open \"sample.txt\" #%zu", i);
      CHECK (mmap (handle[i], actual[i]) != MAP_FAILED,
             "mmap \"sample.txt\" #%zu at %p", i, (void *) actual[i]);
    }

  old = actual[1][0];
  actual[0][0] = old + 1;
  CHECK (actual[1][0] == old + 1, "write to mapping 0 seen in mapping 1");
}
