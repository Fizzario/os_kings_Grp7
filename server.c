/*

Listens on a TCP port and serves clients, running their commands with the
parser and executor from phase 1 and sending the output back over the
socket. Each client is served on a thread of its own, so several can be
connected and running commands at the same time. A client's session ends
when it sends exit or disconnects; the server closes that connection and
logs it, and the other clients carry on. It does not stop on its own.

For each command the flow is:
  recv_msg gets the line from the client
  a child process is forked with its stdout and stderr pointing at two pipes
  the child parses and executes the line, exactly as myshell would
  the server reads stdout then stderr, logs them and passes them to the client
  an empty message tells the client the response is finished
*/

#include <stdio.h>      // perror()
#include <stdlib.h>     // EXIT_SUCCESS, EXIT_FAILURE, malloc(), free()
#include <string.h>     // memset(), strcmp(), strlen()
#include <signal.h>     // signal(), SIGPIPE, SIG_IGN
#include <unistd.h>     // close()
#include <arpa/inet.h>  // socket(), bind(), listen(), accept(), htons(), htonl()
#include <pthread.h>    // pthread_create(), pthread_detach()
#include "myshell.h"    // MAX_LINE
#include "protocol.h"   // send_msg(), recv_msg(), SERVER_PORT, MAX_MSG
#include "clientlog.h"  // client_t, client_init()
#include "tasklog.h"    // the log lines
#include "task.h"       // task_t, task_init(), EXIT_REQUESTED
#include "scheduler.h"  // scheduler_start(), scheduler_submit()

#define RUN_FAILED "Server could not run the command.\n"

/*
How many connections the kernel may hold while the server is busy with
another. One was enough when the server stopped after a single client; now
that it keeps going, a client arriving while another is being accepted has
to wait somewhere rather than be refused.
*/
#define BACKLOG 16


/*
Everything one connected client needs.

The output buffer that used to be here has gone with the code that filled
it: a command's output is now read by the runner, on the scheduler's thread,
and never passes through the client's own.
*/
typedef struct {
  client_t client;          // who this is, for the log
  int      listen_fd;       // closed again by the command child
  char     msg[MAX_MSG + 1];// the command just received, terminated
} session_t;


// creates the socket, binds it to SERVER_PORT and starts listening
static int start_listening(void) {
  int fd, yes = 1;
  struct sockaddr_in addr;

  // AF_INET is IPv4, SOCK_STREAM is TCP
  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd == -1) {
    perror("socket");
    return -1;
  }

  // without this bind fails for a while after the server is restarted
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

  // the port and address have to be in network byte order, INADDR_ANY means
  // accept connections on any address this machine has
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons(SERVER_PORT);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);

  if (bind(fd, (struct sockaddr *) &addr, sizeof addr) == -1) {
    perror("bind");
    close(fd);
    return -1;
  }

  if (listen(fd, BACKLOG) == -1) {
    perror("listen");
    close(fd);
    return -1;
  }

  return fd;
}


/*
Sends an error of the server's own as a whole response: the text, then the
empty message, since the client is waiting for that before it prompts again.

Returns 0, or -1 if the client is gone.
*/
static int send_error(session_t *s, const char *text) {
  tasklog_error(&s->client, text, strlen(text));
  tasklog_blank();

  if (send_msg(s->client.fd, text, strlen(text)) != 0)
    return -1;
  return send_msg(s->client.fd, "", 0);
}


/*
Hands one command to the scheduler and waits for it to be finished with.

Returns 1 to carry on with this client, 0 if the line turned out to be an
exit, and -1 if the client has gone.
*/
static int run_through_scheduler(session_t *s) {
  task_t t;
  int    result = 1;

  if (task_init(&t, &s->client, s->msg) != 0)
    return send_error(s, RUN_FAILED) == 0 ? 1 : -1;

  if (scheduler_submit(&t) != 0) {
    // the queue is full, which only happens with more work outstanding than
    // there are clients to have asked for it. the session carries on
    task_destroy(&t);
    return send_error(s, "Server is too busy, try again.\n") == 0 ? 1 : -1;
  }

  /*
  From submitting until this returns the task belongs to the scheduler, and
  nothing here may touch it. Waiting is the whole of this thread's part in
  running a command: only one task executes at a time, and which one is not
  this thread's business.
  */
  sem_wait(&t.done);

  /*
  The task was dropped rather than run, which happens when its client has
  already gone. There is nobody left to answer.
  */
  if (t.state == TASK_CANCELLED)
    result = -1;

  // the child recognised an exit that the plain comparison could not
  else if (t.exit_status == EXIT_REQUESTED)
    result = 0;

  /*
  The empty message ends the response. The runner sent the output as the
  task produced it; this is what tells the client there is no more coming,
  and it is sent from here because the socket belongs to this thread.
  */
  else if (send_msg(s->client.fd, "", 0) != 0)
    result = -1;

  task_destroy(&t);
  return result;
}


/*
Serves one client until it leaves, then closes its socket and frees its
session.
*/
static void serve_client(session_t *s) {
  size_t len;

  while (1) {
    // blocks until the next command, framing is handled in protocol.c
    int r = recv_msg(s->client.fd, s->msg, sizeof s->msg, &len);

    // 0 is the client closing between messages, the normal way to disconnect
    if (r == 0)
      break;

    // a bad length or a connection cut midway through a message
    if (r < 0)
      break;

    // myclient already refuses these, but the parser's buffers are MAX_LINE
    // so the server can't count on the other end being myclient
    if (len >= MAX_LINE) {
      if (send_error(s, "Command line too long.\n") != 0)
        break;
      continue;
    }

    tasklog_command(&s->client, s->msg);

    // myclient trims exit before sending, so a plain compare catches the
    // usual case without creating a task at all
    if (strcmp(s->msg, "exit") == 0)
      break;

    r = run_through_scheduler(s);
    if (r <= 0)
      break;
  }

  /*
  Anything of this client's that is still queued or running has to go, since
  there is no longer anywhere to send its output.
  */
  scheduler_client_gone(&s->client);

  tasklog_client_disconnected(&s->client);
  tasklog_blank();

  close(s->client.fd);
  free(s);
}


// a thread is handed one pointer, so the session carries all it needs
static void *client_thread(void *arg) {
  session_t *s = arg;

  serve_client(s);
  return NULL;
}


int main(void) {
  int listen_fd;

  /*
  A client that disappears should make a send fail rather than kill the
  server. Without this, one client closing its connection at the wrong
  moment would take the server down and every other client with it.
  */
  signal(SIGPIPE, SIG_IGN);

  listen_fd = start_listening();
  if (listen_fd == -1)
    return EXIT_FAILURE;

  /*
  Started before any client can connect, so that a task submitted by the
  very first command has something waiting to run it.
  */
  if (scheduler_start(listen_fd) != 0) {
    close(listen_fd);
    return EXIT_FAILURE;
  }

  tasklog_server_started();

  while (1) {
    struct sockaddr_in addr;
    socklen_t addrlen = sizeof addr;
    session_t *s;
    pthread_t tid;
    int fd;

    // the address is kept: the log names every client by its number, which
    // client_init works out as the connection is accepted
    fd = accept(listen_fd, (struct sockaddr *) &addr, &addrlen);
    if (fd == -1) {
      perror("accept");
      continue;   // one failed accept is not a reason to stop serving
    }

    s = malloc(sizeof *s);
    if (s == NULL) {
      // nothing can be done for this client, but the ones already connected
      // are unaffected and the next one may well fit
      perror("malloc");
      close(fd);
      continue;
    }

    client_init(&s->client, fd, &addr);
    s->listen_fd = listen_fd;

    // logged before the thread starts: after that the thread owns s, and
    // may well log the client's first command above this line
    tasklog_client_connected(&s->client);

    // one thread per client, so a client waiting for a long task to finish
    // does not stop the others sending theirs
    if (pthread_create(&tid, NULL, client_thread, s) != 0) {
      perror("pthread_create");
      close(fd);
      free(s);
      continue;
    }

    // detached: the server never stops, so nothing would ever join it
    pthread_detach(tid);
  }
}