/*
This file is part of csdr. It is only used when building natively for Windows.

It supplies the small set of POSIX features that csdr.c relies on and that the
Windows C runtime does not have:

 - FIFOs: a path of the form \\.\pipe\<name> is the equivalent of a mkfifo path.
   If no such pipe exists yet, it is created (so there is no separate mkfifo step);
   if another program has already created it, we connect to it.
 - Non-blocking reads (control input) and writes (tee, S-meter output).
 - SIGPIPE: csdr has to exit when the next process in the pipeline is gone.
*/
#pragma once

#ifdef _WIN32

#include <io.h>
#include <fcntl.h>
#include <sys/types.h>

//Switch the standard streams and all files opened later to binary mode.
void win32_init(void);

//Like open(..., flags) followed by setting O_NONBLOCK. Returns -1 on failure.
//Opening a pipe for writing waits until there is a reader, just like a FIFO does.
int win32_open_nonblock(const char* path, int flags);

//Like read() and write() on a descriptor with O_NONBLOCK set:
//they return -1 with errno == EAGAIN instead of waiting.
int win32_read_nonblock(int fd, void* buf, unsigned count);
int win32_write_nonblock(int fd, const void* buf, unsigned count);

//Flush stdout, and exit if nobody is reading it anymore.
void win32_flush_stdout(void);

//usleep() that is not rounded up to the 15.6 ms system timer tick.
void win32_usleep(unsigned usec);

//Implementation of "csdr fifo". Returns the process exit code.
int win32_fifo(int buffer_size, int num_buffers);

#endif
