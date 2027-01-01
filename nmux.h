#include <stdio.h>
#include <stdlib.h>
#include <getopt.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <io.h>
#else
#include <poll.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#endif
#include "tsmpool.h"

#define MSG_START "nmux: "
#define NMUX_DEBUG 0

#ifdef _WIN32
//On Windows, sockets are not file descriptors, and socket functions do not set errno.
typedef SOCKET socket_t;
#define SOCKET_ERRNO WSAGetLastError()
#define SOCKET_EAGAIN WSAEWOULDBLOCK
#define MSG_NOSIGNAL 0
#define poll WSAPoll
#else
typedef int socket_t;
#define INVALID_SOCKET (-1)
#define SOCKET_ERRNO errno
#define SOCKET_EAGAIN EAGAIN
#define closesocket close
#endif

typedef enum client_status_e
{
	CS_CREATED,
	CS_THREAD_RUNNING,
	CS_THREAD_FINISHED
} client_status_t;


typedef struct client_s
{
	struct sockaddr_in addr;
	socket_t socket;
	int error; //set to non-zero on error (data transfer failed)
	pthread_t thread;
    tsmthread_t* tsmthread;
	client_status_t status;
    //the following members are there to give access to some global variables inside the thread:
    tsmpool* lpool; 
    int sleeping;
} client_t;

void print_exit(const char* why);
void sig_handler(int signo);
void* client_thread (void* param);
void error_exit(const char* why);
void socket_error_exit(const char* why);
void add_client(socket_t new_socket, struct sockaddr_in* addr_cli);
void process_input();
int set_socket_nonblocking(socket_t socket);
#ifdef _WIN32
void* accept_thread(void* param);
void close_clients();
#else
void maxfd(int* maxfd, int fd);
int set_nonblocking(int fd);
#endif
