#include "kernel/types.h"
#include "kernel/fcntl.h"
#include "user/user.h"

#include "ai_student_impl.h"

enum prefetch_state {
  PREFETCH_EMPTY,
  PREFETCH_PENDING,
  PREFETCH_READY,
  PREFETCH_FAILED,
};

// Each worker process owns one session. After fork, the helper uses its own
// copy of record as scratch and sends the actual bytes through the reply pipe.
static struct {
  struct ai_session *owner;
  int request_fd;
  int reply_fd;
  int next_request;
  enum prefetch_state state;
  char record[AI_KV_FILE_BYTES];
} prefetch;

static int
read_exact(int fd, void *buffer, int bytes)
{
  char *cursor = buffer;
  while(bytes > 0) {
    int count = read(fd, cursor, bytes);
    if(count <= 0)
      return -1;
    cursor += count;
    bytes -= count;
  }
  return 0;
}

static int
write_exact(int fd, const void *buffer, int bytes)
{
  const char *cursor = buffer;
  while(bytes > 0) {
    int count = write(fd, cursor, bytes);
    if(count <= 0)
      return -1;
    cursor += count;
    bytes -= count;
  }
  return 0;
}

static int
prefetch_worker(struct ai_session *session, int request_fd, int reply_fd)
{
  char name[AI_STREAM_NAME_LEN];
  ai_student_kv_name(name, session->worker);
  int fd = open(name, O_RDONLY);
  if(fd < 0)
    return 1;

  for(int expected = 0; expected < session->requests; expected++) {
    int request;
    if(read_exact(request_fd, &request, sizeof(request)) < 0)
      break;
    if(request != expected ||
       read_exact(fd, prefetch.record, sizeof(prefetch.record)) < 0 ||
       write_exact(reply_fd, &request, sizeof(request)) < 0 ||
       write_exact(reply_fd, prefetch.record, sizeof(prefetch.record)) < 0)
      return 1;
  }
  return 0;
}

int
ai_student_prefetch_begin(struct ai_session *session)
{
  int request_pipe[2], reply_pipe[2];
  if(!session || prefetch.owner || session->worker < 0 ||
     session->worker >= AI_MAX_WORKERS || session->requests <= 0 ||
     session->requests > AI_MAX_REQUESTS)
    return -1;
  if(pipe(request_pipe) < 0)
    return -1;
  if(pipe(reply_pipe) < 0) {
    close(request_pipe[0]);
    close(request_pipe[1]);
    return -1;
  }

  int pid = fork();
  if(pid == 0) {
    close(request_pipe[1]);
    close(reply_pipe[0]);
    exit(prefetch_worker(session, request_pipe[0], reply_pipe[1]));
  }
  close(request_pipe[0]);
  close(reply_pipe[1]);
  if(pid < 0) {
    close(request_pipe[1]);
    close(reply_pipe[0]);
    return -1;
  }

  prefetch.request_fd = request_pipe[1];
  prefetch.reply_fd = reply_pipe[0];
  prefetch.next_request = 0;
  prefetch.state = PREFETCH_EMPTY;
  prefetch.owner = session;
  return 0;
}

static int
prefetch_fail(void)
{
  prefetch.state = PREFETCH_FAILED;
  return -1;
}

int
ai_student_prefetch_next(struct ai_session *session, int request)
{
  if(!session || prefetch.owner != session)
    return -1;
  if(prefetch.state != PREFETCH_EMPTY || request != prefetch.next_request ||
     request >= session->requests ||
     write_exact(prefetch.request_fd, &request, sizeof(request)) < 0)
    return prefetch_fail();
  prefetch.state = PREFETCH_PENDING;
  return 0;
}

int
ai_student_prefetch_wait(struct ai_session *session, int request)
{
  int reply;
  if(!session || prefetch.owner != session)
    return -1;
  if(prefetch.state != PREFETCH_PENDING || request != prefetch.next_request ||
     read_exact(prefetch.reply_fd, &reply, sizeof(reply)) < 0 ||
     reply != request ||
     read_exact(prefetch.reply_fd, prefetch.record, sizeof(prefetch.record)) < 0)
    return prefetch_fail();
  prefetch.state = PREFETCH_READY;
  return 0;
}

int
ai_student_prefetch_restore(struct ai_session *session, int request,
                            struct kv_entry *kv, struct ai_io *io)
{
  if(!session || prefetch.owner != session)
    return -1;
  if(!kv || !io || prefetch.state != PREFETCH_READY ||
     request != prefetch.next_request)
    return prefetch_fail();

  memmove(kv, prefetch.record, sizeof(prefetch.record));
  io->kv_read_bytes += sizeof(prefetch.record);
  prefetch.next_request++;
  prefetch.state = PREFETCH_EMPTY;
  return 0;
}

void
ai_student_prefetch_end(struct ai_session *session)
{
  if(!session || prefetch.owner != session)
    return;

  // Closing both endpoints wakes the helper whether it is waiting for a
  // request or blocked writing a reply. It is the worker's only child.
  close(prefetch.request_fd);
  close(prefetch.reply_fd);
  wait(0);
  prefetch.owner = 0;
}
