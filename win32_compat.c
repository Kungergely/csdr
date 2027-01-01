/*
This file is part of csdr. It is only used when building natively for Windows.
See win32_compat.h for what it is about.
*/
#ifdef _WIN32

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <pthread.h>
#include "win32_compat.h"

#ifndef PIPE_REJECT_REMOTE_CLIENTS
#define PIPE_REJECT_REMOTE_CLIENTS 8
#endif
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 2
#endif

#define PIPE_BUFSIZE 65536 //same as the default capacity of a FIFO on Linux

void win32_init(void)
{
    _fmode = _O_BINARY;
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
}

void win32_flush_stdout(void)
{
    if(fflush(stdout) || ferror(stdout)) exit(1);
}

void win32_usleep(unsigned usec)
{
    static HANDLE timer = NULL;
    static int initialized = 0;
    if(!initialized)
    {
        initialized = 1;
        //High resolution timers need Windows 10 1803. Otherwise raise the system timer rate.
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if(!timer) timeBeginPeriod(1);
    }
    LARGE_INTEGER due;
    due.QuadPart = -10LL*usec; //relative time, in 100 ns units
    if(timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, INFINITE);
    else Sleep((usec+999)/1000);
}

/*
  Named pipes
*/

static int is_pipe_path(const char* path)
{
    static const char prefix[] = "\\\\.\\pipe\\";
    for(int i=0; prefix[i]; i++)
    {
        char c = (path[i]=='/') ? '\\' : path[i];
        if(c>='A' && c<='Z') c += 'a'-'A';
        if(c != prefix[i]) return 0;
    }
    return 1;
}

static void print_win32_error(const char* what, const char* path)
{
    fprintf(stderr, "csdr: %s %s failed (Windows error %lu)\n", what, path, GetLastError());
}

static HANDLE create_pipe_instance(const char* path, DWORD direction, DWORD extra_flags)
{
    return CreateNamedPipeA(path, direction|extra_flags,
        PIPE_TYPE_BYTE|PIPE_READMODE_BYTE|PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES, PIPE_BUFSIZE, PIPE_BUFSIZE, 0, NULL);
}

static int wait_for_client(HANDLE pipe)
{
    //ERROR_NO_DATA: the client has connected, and it is already gone again, but it might have left data in the pipe.
    return ConnectNamedPipe(pipe, NULL) || GetLastError()==ERROR_PIPE_CONNECTED || GetLastError()==ERROR_NO_DATA;
}

//Connect to a pipe that another program has created.
static HANDLE connect_to_pipe(const char* path, DWORD access)
{
    for(;;)
    {
        HANDLE h = CreateFileA(path, access, 0, NULL, OPEN_EXISTING, 0, NULL);
        if(h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) return h;
        if(!WaitNamedPipeA(path, 5000)) return INVALID_HANDLE_VALUE;
    }
}

//Reading from a pipe we have created: any number of writers can come and go, one after the other or at the
//same time, like they can with a FIFO. A thread accepts them, and passes on what they write to an anonymous pipe.
typedef struct pipe_server_s
{
    char* path;
    HANDLE pipe;
    HANDLE output;
} pipe_server_t;

static void* pipe_server_thread(void* param)
{
    pipe_server_t* s = (pipe_server_t*)param;
    char buf[4096];
    for(;;)
    {
        if(!wait_for_client(s->pipe)) { print_win32_error("waiting for a writer on", s->path); return NULL; }
        //The next writer can already connect while we are still reading from this one.
        HANDLE next = create_pipe_instance(s->path, PIPE_ACCESS_INBOUND, 0);
        DWORD bytes_read, bytes_written;
        while(ReadFile(s->pipe, buf, sizeof(buf), &bytes_read, NULL))
            if(bytes_read && !WriteFile(s->output, buf, bytes_read, &bytes_written, NULL)) return NULL;
        CloseHandle(s->pipe);
        if(next == INVALID_HANDLE_VALUE) { print_win32_error("creating", s->path); return NULL; }
        s->pipe = next;
    }
}

static int open_pipe_for_reading(const char* path)
{
    HANDLE h = connect_to_pipe(path, GENERIC_READ);
    if(h != INVALID_HANDLE_VALUE) return _open_osfhandle((intptr_t)h, _O_RDONLY|_O_BINARY);
    if(GetLastError() != ERROR_FILE_NOT_FOUND) { print_win32_error("opening", path); return -1; }

    pipe_server_t* s = (pipe_server_t*)calloc(1, sizeof(pipe_server_t));
    s->path = _strdup(path);
    s->pipe = create_pipe_instance(path, PIPE_ACCESS_INBOUND, FILE_FLAG_FIRST_PIPE_INSTANCE);
    if(s->pipe == INVALID_HANDLE_VALUE) { print_win32_error("creating", path); return -1; }
    HANDLE read_end;
    if(!CreatePipe(&read_end, &s->output, NULL, PIPE_BUFSIZE)) { print_win32_error("creating pipe for", path); return -1; }
    pthread_t thread;
    if(pthread_create(&thread, NULL, pipe_server_thread, s)) { fprintf(stderr, "csdr: pthread_create() failed\n"); return -1; }
    pthread_detach(thread);
    return _open_osfhandle((intptr_t)read_end, _O_RDONLY|_O_BINARY);
}

//Writing to a pipe: a thread does the (blocking) writes from a circular buffer, which
//plays the role of the FIFO buffer in the Linux kernel. If it is full, we return EAGAIN.
typedef struct pipe_writer_s
{
    int fd; //dummy descriptor to identify this writer
    char* path;
    HANDLE pipe;
    char buffer[PIPE_BUFSIZE];
    unsigned read_pos;
    unsigned used;
    int failed;
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    struct pipe_writer_s* next;
} pipe_writer_t;

static pipe_writer_t* pipe_writers = NULL;

static void* pipe_writer_thread(void* param)
{
    pipe_writer_t* w = (pipe_writer_t*)param;
    pthread_mutex_lock(&w->mutex);
    for(;;)
    {
        while(!w->used) pthread_cond_wait(&w->changed, &w->mutex);
        unsigned chunk = PIPE_BUFSIZE - w->read_pos;
        if(chunk > w->used) chunk = w->used;
        pthread_mutex_unlock(&w->mutex);
        DWORD bytes_written = 0;
        int ok = WriteFile(w->pipe, w->buffer+w->read_pos, chunk, &bytes_written, NULL);
        pthread_mutex_lock(&w->mutex);
        w->read_pos = (w->read_pos+bytes_written) % PIPE_BUFSIZE;
        w->used -= bytes_written;
        if(!ok) w->failed = 1;
        pthread_cond_broadcast(&w->changed);
        if(!ok) break;
    }
    pthread_mutex_unlock(&w->mutex);
    return NULL;
}

//What has been written successfully must still reach the reader after we exit.
static void drain_pipe_writers(void)
{
    for(pipe_writer_t* w = pipe_writers; w; w = w->next)
    {
        pthread_mutex_lock(&w->mutex);
        while(w->used && !w->failed) pthread_cond_wait(&w->changed, &w->mutex);
        pthread_mutex_unlock(&w->mutex);
        if(!w->failed) FlushFileBuffers(w->pipe);
    }
}

static int open_pipe_for_writing(const char* path)
{
    HANDLE h = connect_to_pipe(path, GENERIC_WRITE);
    if(h == INVALID_HANDLE_VALUE)
    {
        if(GetLastError() != ERROR_FILE_NOT_FOUND) { print_win32_error("opening", path); return -1; }
        h = create_pipe_instance(path, PIPE_ACCESS_OUTBOUND, FILE_FLAG_FIRST_PIPE_INSTANCE);
        if(h == INVALID_HANDLE_VALUE) { print_win32_error("creating", path); return -1; }
        fprintf(stderr, "csdr: waiting for a reader on %s\n", path);
        if(!wait_for_client(h)) { print_win32_error("waiting for a reader on", path); return -1; }
    }
    pipe_writer_t* w = (pipe_writer_t*)calloc(1, sizeof(pipe_writer_t));
    w->fd = _open("NUL", _O_WRONLY|_O_BINARY);
    w->path = _strdup(path);
    w->pipe = h;
    pthread_mutex_init(&w->mutex, NULL);
    pthread_cond_init(&w->changed, NULL);
    pthread_t thread;
    if(pthread_create(&thread, NULL, pipe_writer_thread, w)) { fprintf(stderr, "csdr: pthread_create() failed\n"); return -1; }
    pthread_detach(thread);
    if(!pipe_writers) atexit(drain_pipe_writers);
    w->next = pipe_writers;
    pipe_writers = w;
    return w->fd;
}

int win32_open_nonblock(const char* path, int flags)
{
    int writing = (flags & (_O_WRONLY|_O_RDWR)) != 0;
    if(is_pipe_path(path)) return (writing) ? open_pipe_for_writing(path) : open_pipe_for_reading(path);
    return _open(path, flags|_O_BINARY, _S_IREAD|_S_IWRITE);
}

int win32_read_nonblock(int fd, void* buf, unsigned count)
{
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if(h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if(GetFileType(h) == FILE_TYPE_PIPE)
    {
        DWORD available = 0;
        if(!PeekNamedPipe(h, NULL, 0, NULL, &available, NULL)) return 0; //the other end has been closed
        if(!available) { errno = EAGAIN; return -1; }
        if(count > available) count = available;
    }
    DWORD bytes_read = 0;
    return (ReadFile(h, buf, count, &bytes_read, NULL)) ? (int)bytes_read : 0;
}

int win32_write_nonblock(int fd, const void* buf, unsigned count)
{
    pipe_writer_t* w = pipe_writers;
    while(w && w->fd != fd) w = w->next;
    if(!w) return _write(fd, buf, count); //regular file

    pthread_mutex_lock(&w->mutex);
    if(w->failed)
    {
        //This is where a SIGPIPE would terminate us on Linux.
        pthread_mutex_unlock(&w->mutex);
        fprintf(stderr, "csdr: the reader of %s is gone, exiting.\n", w->path);
        exit(1);
    }
    unsigned accepted = 0;
    while(accepted < count && w->used < PIPE_BUFSIZE)
    {
        unsigned write_pos = (w->read_pos + w->used) % PIPE_BUFSIZE;
        unsigned chunk = (write_pos < w->read_pos) ? w->read_pos - write_pos : PIPE_BUFSIZE - write_pos;
        if(chunk > PIPE_BUFSIZE - w->used) chunk = PIPE_BUFSIZE - w->used;
        if(chunk > count - accepted) chunk = count - accepted;
        memcpy(w->buffer + write_pos, (const char*)buf + accepted, chunk);
        w->used += chunk;
        accepted += chunk;
    }
    if(accepted) pthread_cond_broadcast(&w->changed);
    pthread_mutex_unlock(&w->mutex);
    if(!accepted && count) { errno = EAGAIN; return -1; }
    return accepted;
}

/*
  csdr fifo

  Windows cannot select() on pipes, so the two ends of the circular buffer are served by two threads:
  the main thread always keeps reading stdin, and the writer thread may block on stdout for as long as it
  has to. One of the buffers is always reserved for reading into. If all the others are waiting to be
  written, the block that has just been read is discarded.
*/
typedef struct fifo_s
{
    char** buffers;
    int* lengths;
    int num_buffers;
    int read_index; //next buffer to be written to stdout
    int filled;     //number of buffers waiting to be written to stdout
    int finished;   //there will be no more input
    pthread_mutex_t mutex;
    pthread_cond_t changed;
} fifo_t;

static void* fifo_writer_thread(void* param)
{
    fifo_t* f = (fifo_t*)param;
    pthread_mutex_lock(&f->mutex);
    for(;;)
    {
        while(!f->filled && !f->finished) pthread_cond_wait(&f->changed, &f->mutex);
        if(!f->filled) break;
        int i = f->read_index;
        pthread_mutex_unlock(&f->mutex);
        //The main thread can be inside fread() now, and exit() would wait for it to release stdin. Thus _exit().
        if(fwrite(f->buffers[i], 1, f->lengths[i], stdout) != (size_t)f->lengths[i] || fflush(stdout)) _exit(1);
        pthread_mutex_lock(&f->mutex);
        f->read_index = (i+1) % f->num_buffers;
        f->filled--;
    }
    pthread_mutex_unlock(&f->mutex);
    return NULL;
}

int win32_fifo(int buffer_size, int num_buffers)
{
    fifo_t f;
    memset(&f, 0, sizeof(f));
    f.num_buffers = num_buffers;
    f.buffers = (char**)calloc(num_buffers, sizeof(char*));
    f.lengths = (int*)calloc(num_buffers, sizeof(int));
    if(!f.buffers || !f.lengths) { fprintf(stderr, "csdr fifo: out of memory\n"); return -1; }
    for(int i=0; i<num_buffers; i++)
        if(!(f.buffers[i] = (char*)malloc(buffer_size))) { fprintf(stderr, "csdr fifo: out of memory\n"); return -1; }
    pthread_mutex_init(&f.mutex, NULL);
    pthread_cond_init(&f.changed, NULL);
    win32_flush_stdout(); //the buffer size header, if there is any

    pthread_t writer;
    if(pthread_create(&writer, NULL, fifo_writer_thread, &f)) { fprintf(stderr, "csdr fifo: pthread_create() failed\n"); return -1; }

    int write_index = 0;
    int overrun_shown = 0;
    for(;;)
    {
        int length = fread(f.buffers[write_index], 1, buffer_size, stdin);
        int finished = length < buffer_size;
        int overrun = 0;
        pthread_mutex_lock(&f.mutex);
        if(length)
        {
            if(f.filled < num_buffers-1)
            {
                f.lengths[write_index] = length;
                write_index = (write_index+1) % num_buffers;
                f.filled++;
            }
            else overrun = 1;
        }
        f.finished = finished;
        pthread_cond_signal(&f.changed);
        pthread_mutex_unlock(&f.mutex);
        if(overrun && !overrun_shown) fprintf(stderr, "csdr fifo: circular buffer full, dropping samples\n");
        overrun_shown = overrun;
        if(finished) break;
    }
    pthread_join(writer, NULL);
    return 0;
}

#endif
