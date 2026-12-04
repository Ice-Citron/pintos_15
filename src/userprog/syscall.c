#include "userprog/syscall.h"
#include "userprog/process.h"
#include "userprog/safemem.h"
#include "devices/input.h"
#include "devices/shutdown.h"
#include "threads/interrupt.h"
#include "threads/palloc.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#ifdef VM
#include "vm/mmap.h"
#endif
#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include <debug.h>
#include <stdio.h>
#include <syscall-nr.h>
#include <stdbool.h>

/* Most arguments any system call takes. */
#define SYSCALL_MAX_ARGS 3

/* Room for a file name copied from user memory, with its null byte. It holds
   one character more than NAME_MAX, so a name that is too long is still too
   long once cut, and the file system rejects it */
#define SYSCALL_NAME_SIZE (NAME_MAX + 2)

/* A system call: takes its arguments, already read from the user stack,
   and returns the value the user program finds in eax. */
typedef uint32_t syscall_func (const uint32_t *args);

/* How to run one system call. */
struct syscall
  {
    syscall_func *func;         /* Does the work. */
    int argc;                   /* Number of arguments it takes. */
  };

static void syscall_handler (struct intr_frame *);
static uint32_t syscall_halt (const uint32_t *args);
static uint32_t syscall_exit (const uint32_t *args);
static uint32_t syscall_exec (const uint32_t *args);
static uint32_t syscall_wait (const uint32_t *args);
static uint32_t syscall_create (const uint32_t *args);
static uint32_t syscall_remove (const uint32_t *args);
static uint32_t syscall_open (const uint32_t *args);
static uint32_t syscall_filesize (const uint32_t *args);
static uint32_t syscall_read (const uint32_t *args);
static uint32_t syscall_write (const uint32_t *args);
static uint32_t syscall_seek (const uint32_t *args);
static uint32_t syscall_tell (const uint32_t *args);
static uint32_t syscall_close (const uint32_t *args);
#ifdef VM
static uint32_t syscall_mmap (const uint32_t *args);
static uint32_t syscall_munmap (const uint32_t *args);
#endif

/* Every system call, indexed by its number (lib/syscall-nr.h). */
static const struct syscall syscalls[] =
  {
    [SYS_HALT] = {syscall_halt, 0},
    [SYS_EXIT] = {syscall_exit, 1},
    [SYS_EXEC] = {syscall_exec, 1},
    [SYS_WAIT] = {syscall_wait, 1},
    [SYS_CREATE] = {syscall_create, 2},
    [SYS_REMOVE] = {syscall_remove, 1},
    [SYS_OPEN] = {syscall_open, 1},
    [SYS_FILESIZE] = {syscall_filesize, 1},
    [SYS_READ] = {syscall_read, 3},
    [SYS_WRITE] = {syscall_write, 3},
    [SYS_SEEK] = {syscall_seek, 2},
    [SYS_TELL] = {syscall_tell, 1},
    [SYS_CLOSE] = {syscall_close, 1},
#ifdef VM
    [SYS_MMAP] = {syscall_mmap, 2},
    [SYS_MUNMAP] = {syscall_munmap, 1},
#endif
  };

/* Number of entries in SYSCALLS. */
#define SYSCALL_CNT (sizeof syscalls / sizeof *syscalls)

/* Registers the handler for int $0x30, which user programs use to make a
   system call */
void
syscall_init (void)
{
  intr_register_int (0x30, 3, INTR_ON, syscall_handler, "syscall");
}

/* Reads the system call number and arguments from the user stack in F,
   runs the system call and puts its result in F's eax.  Kills the process
   if the number is unknown or any of it is not in user memory. */
static void
syscall_handler (struct intr_frame *f)
{
  uint32_t syscall_num;
  uint32_t args[SYSCALL_MAX_ARGS];
  const struct syscall *call;
  int i;

  /* page_pin () needs the user esp to tell a stack access from a bad one,
    and kernel page faults do not save it */
  thread_current ()->process->user_esp = f->esp;

  syscall_num = safemem_read_syscall_num (f);
  if (syscall_num >= SYSCALL_CNT || syscalls[syscall_num].func == NULL)
    {
      process_exit (PROC_ERR);
    }

  call = &syscalls[syscall_num];
  for (i = 0; i < call->argc; i++)
    {
      args[i] = safemem_read_syscall_arg (f, i);
    }
  f->eax = call->func (args);
}

/* halt (): shuts PintOS down. */
static uint32_t
syscall_halt (const uint32_t *args UNUSED)
{
  shutdown_power_off ();
}

/* exit (status): ends the current process, reporting STATUS to its
   parent. */
static uint32_t
syscall_exit (const uint32_t *args)
{
  process_exit ((int) args[0]);
}

/* exec (cmd_line): runs the program named in CMD_LINE, passing it the rest
   of the line as arguments.  Returns the new process's pid, or -1 if the
   program cannot be loaded.  Kills the caller if CMD_LINE is not a valid
   string. */
static uint32_t
syscall_exec (const uint32_t *args)
{
  const char *cmd_line = (const char *) args[0];
  char *copy = palloc_get_page (0);
  uint32_t pid;

  if (copy == NULL)
    {
      return TID_ERROR;
    }

  /* Copy CMD_LINE because process_execute () reads all of it in kernel mode,
     where page faults are not handled. process_execute () cuts a long line
     at a page too, so cutting the copy there changes nothing */
  if (!safemem_copy_string (copy, cmd_line, PGSIZE))
    {
      palloc_free_page (copy);
      process_exit (PROC_ERR);
    }
  pid = process_execute (copy);
  palloc_free_page (copy);
  return pid;
}

/* wait (pid): waits for child process PID to exit and returns its exit
   status, or -1 if PID is not a child of the caller, was already waited
   for, or was killed by the kernel.  A pid is the child's tid. */
static uint32_t
syscall_wait (const uint32_t *args)
{
  return process_wait ((tid_t) args[0]);
}

/* create (file, initial_size): creates a file called FILE of INITIAL_SIZE
   bytes.  Returns true if successful, false otherwise. */
static uint32_t
syscall_create (const uint32_t *args)
{
  const char *file = (const char *) args[0];
  char name[SYSCALL_NAME_SIZE];
  unsigned initial_size = (unsigned) args[1];

  /* Copy FILE so filesys_create () cannot page fault while it holds the
     file system lock */
  if (!safemem_copy_string (name, file, sizeof name))
    {
      process_exit (PROC_ERR);
    }

  /* filesys_create() takes the size as an off_t, which can't hold more
     than INT32_MAX.  A bigger size would turn negative and panic the
     kernel. */
  return initial_size <= INT32_MAX && filesys_create (name, initial_size);
}

/* remove (file): deletes the file called FILE.  Returns true if
   successful, false otherwise. */
static uint32_t
syscall_remove (const uint32_t *args)
{
  const char *file = (const char *) args[0];
  char name[SYSCALL_NAME_SIZE];

  /* Copy FILE so filesys_remove () cannot page fault while it holds the
     file system lock */
  if (!safemem_copy_string (name, file, sizeof name))
    {
      process_exit (PROC_ERR);
    }
  return filesys_remove (name);
}

/* open (file): opens the file called FILE.  Returns its new file
   descriptor, or FD_ERR if it could not be opened. */
static uint32_t
syscall_open (const uint32_t *args)
{
  const char *file = (const char *) args[0];
  char name[SYSCALL_NAME_SIZE];
  struct file *opened_file;
  int fd;

  /* Copy FILE so filesys_open () cannot page fault while it holds the
     file system lock */
  if (!safemem_copy_string (name, file, sizeof name))
    {
      process_exit (PROC_ERR);
    }
  opened_file = filesys_open (name);
  if (opened_file == NULL)
    {
      return FD_ERR;
    }
  fd = process_fd_add (opened_file);
  if (fd == FD_ERR)
    {
      file_close (opened_file);
    }
  return fd;
}

/* filesize (fd): returns the size, in bytes, of the file open as FD, or
   FD_ERR if FD is not open. */
static uint32_t
syscall_filesize (const uint32_t *args)
{
  struct file *file = process_fd_lookup_file ((int) args[0]);

  if (file == NULL)
    {
      return FD_ERR;
    }
  return file_length (file);
}

/* read (fd, buffer, size): reads SIZE bytes from FD, or from the keyboard
   if FD is STDIN_FILENO, into BUFFER.  Returns the number of bytes read
   (0 at end of file), or FD_ERR if FD is not open.  Kills the caller if
   BUFFER is not writable user memory. */
static uint32_t
syscall_read (const uint32_t *args)
{
  int fd = (int) args[0];
  uint8_t *buffer = (uint8_t *) args[1];
  unsigned size = (unsigned) args[2];
  struct file *file = NULL;
  unsigned done = 0;

  if (!safemem_is_writable_buf (buffer, size))
    {
      process_exit (PROC_ERR);
    }
  if (fd != STDIN_FILENO)
    {
      file = process_fd_lookup_file (fd);
      if (file == NULL)
        {
          return FD_ERR;
        }
    }

  /* One page at a time so a big buffer never needs more than one pinned
     frame. The pin stops file_read () page faulting, which panics the
     kernel */
  while (done < size)
    {
      uint8_t *chunk = buffer + done;
      unsigned chunk_size = PGSIZE - pg_ofs (chunk);
      unsigned got;

      if (chunk_size > size - done)
        {
          chunk_size = size - done;
        }
      if (!safemem_pin_range (chunk, chunk + chunk_size, true))
        {
          process_exit (PROC_ERR);
        }
      if (fd == STDIN_FILENO)
        {
          for (got = 0; got < chunk_size; got++)
            {
              chunk[got] = input_getc ();
            }
        }
      else
        {
          got = file_read (file, chunk, chunk_size);
        }
      safemem_unpin_range (chunk, chunk + chunk_size);

      done += got;
      if (got < chunk_size)
        {
          break;
        }
    }
  return done;
}

/* write (fd, buffer, size): writes SIZE bytes from BUFFER to FD, or to the
   console if FD is STDOUT_FILENO.  Returns the number of bytes written,
   which may be less than SIZE at the end of a file, since files cannot
   grow, or 0 if FD is not open.  Kills the caller if BUFFER is not user
   memory. */
static uint32_t
syscall_write (const uint32_t *args)
{
  int fd = (int) args[0];
  const uint8_t *buffer = (const uint8_t *) args[1];
  unsigned size = (unsigned) args[2];
  struct file *file = NULL;
  unsigned done = 0;

  if (!safemem_is_valid_buf (buffer, size))
    {
      process_exit (PROC_ERR);
    }
  if (fd != STDOUT_FILENO)
    {
      file = process_fd_lookup_file (fd);
      if (file == NULL)
        {
          return 0;
        }
    }

  /* One page at a time so a big buffer never needs more than one pinned
     frame. The pin stops file_write () page faulting, which panics the
     kernel */
  while (done < size)
    {
      const uint8_t *chunk = buffer + done;
      unsigned chunk_size = PGSIZE - pg_ofs (chunk);
      unsigned put;

      /* A console write of up to a page is one putbuf () call so output from
         other processes cannot land in the middle of it */
      if (fd == STDOUT_FILENO && size <= PGSIZE)
        {
          chunk_size = size;
        }
      if (chunk_size > size - done)
        {
          chunk_size = size - done;
        }
      if (!safemem_pin_range (chunk, chunk + chunk_size, false))
        {
          process_exit (PROC_ERR);
        }
      if (fd == STDOUT_FILENO)
        {
          putbuf ((const char *) chunk, chunk_size);
          put = chunk_size;
        }
      else
        {
          put = file_write (file, chunk, chunk_size);
        }
      safemem_unpin_range (chunk, chunk + chunk_size);

      done += put;
      if (put < chunk_size)
        {
          break;
        }
    }
  return done;
}

/* seek (fd, position): makes POSITION, in bytes from the start of the
   file, the next byte to be read or written in open file FD.  Returns 0. */
static uint32_t
syscall_seek (const uint32_t *args)
{
  struct file *file = process_fd_lookup_file ((int) args[0]);
  unsigned position = (unsigned) args[1];

  if (file != NULL && position <= INT32_MAX)
    {
      file_seek (file, position);
    }
  return 0;
}

/* tell (fd): returns the position of the next byte to be read or written
   in open file FD, in bytes from the start of the file, or 0 if FD is not
   open. */
static uint32_t
syscall_tell (const uint32_t *args)
{
  struct file *file = process_fd_lookup_file ((int) args[0]);

  if (file == NULL)
    {
      return 0;
    }
  return file_tell (file);
}

/* close (fd): closes file descriptor FD.  Returns 0. */
static uint32_t
syscall_close (const uint32_t *args)
{
  file_close (process_fd_remove ((int) args[0]));
  return 0;
}

#ifdef VM
/* mmap (fd, addr): maps the file open as FD into memory at ADDR.  Returns
   the new mapping's id, or MAP_FAILED if the file cannot be mapped. */
static uint32_t
syscall_mmap (const uint32_t *args)
{
  return mmap_map ((int) args[0], (void *) args[1]);
}

/* munmap (mapping): removes MAPPING, writing dirty pages back to its file. */
static uint32_t
syscall_munmap (const uint32_t *args)
{
  mmap_unmap ((mapid_t) args[0]);
  return 0;
}
#endif
