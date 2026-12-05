#include "kernel/types.h"
#include "kernel/fcntl.h"
#include "user/user.h"

#include "ai_student_impl.h"

enum {
  KV_PHASE_SLOT = 4,
  KV_FD_SLOT,
  KV_NEXT_SLOT,
};

enum kv_phase {
  KV_UNINITIALIZED,
  KV_IDLE,
  KV_WRITING,
  KV_WRITTEN,
  KV_READING,
  KV_FAILED,
};

static int
kv_request_ready(struct ai_session *session, enum kv_phase phase, int request)
{
  return session->state[KV_PHASE_SLOT] == phase &&
         session->state[KV_FD_SLOT] >= 0 &&
         request >= 0 && request < session->requests &&
         request == session->state[KV_NEXT_SLOT];
}

int
ai_student_kv_begin(struct ai_session *session)
{
  if(session->state[KV_PHASE_SLOT] != KV_UNINITIALIZED ||
     session->worker < 0 || session->worker >= AI_MAX_WORKERS ||
     session->requests < 1 || session->requests > AI_MAX_REQUESTS)
    return -1;

  session->state[KV_PHASE_SLOT] = KV_IDLE;
  session->state[KV_FD_SLOT] = -1;
  session->state[KV_NEXT_SLOT] = 0;
  return 0;
}

int
ai_student_kv_begin_write(struct ai_session *session)
{
  char name[AI_STREAM_NAME_LEN];
  int fd;

  if(session->state[KV_PHASE_SLOT] != KV_IDLE)
    return -1;

  ai_student_kv_name(name, session->worker);
  fd = open(name, O_CREATE | O_TRUNC | O_WRONLY);
  if(fd < 0) {
    // open may create the temporary file before failing to allocate an fd.
    session->state[KV_PHASE_SLOT] = KV_FAILED;
    return -1;
  }
  session->state[KV_FD_SLOT] = fd;
  session->state[KV_PHASE_SLOT] = KV_WRITING;
  return 0;
}

int
ai_student_kv_store(struct ai_session *session, int request,
                    struct kv_entry *kv, struct ai_io *io)
{
  const char *bytes = (const char *)kv;
  int remaining = AI_KV_FILE_BYTES;
  int n;

  if(!kv || !io || !kv_request_ready(session, KV_WRITING, request))
    return -1;

  while(remaining > 0) {
    n = write(session->state[KV_FD_SLOT], bytes, remaining);
    if(n <= 0) {
      // The file offset may have advanced, so this stream cannot be retried.
      session->state[KV_PHASE_SLOT] = KV_FAILED;
      return -1;
    }
    bytes += n;
    remaining -= n;
  }
  io->kv_write_bytes += AI_KV_FILE_BYTES;
  session->state[KV_NEXT_SLOT]++;
  return 0;
}

int
ai_student_kv_end_write(struct ai_session *session)
{
  int fd;

  if(session->state[KV_PHASE_SLOT] != KV_WRITING ||
     session->state[KV_NEXT_SLOT] != session->requests)
    return -1;

  fd = session->state[KV_FD_SLOT];
  session->state[KV_FD_SLOT] = -1;
  if(close(fd) < 0) {
    session->state[KV_PHASE_SLOT] = KV_FAILED;
    return -1;
  }
  session->state[KV_PHASE_SLOT] = KV_WRITTEN;
  return 0;
}

int
ai_student_kv_begin_read(struct ai_session *session)
{
  char name[AI_STREAM_NAME_LEN];
  int fd;

  if(session->state[KV_PHASE_SLOT] != KV_WRITTEN)
    return -1;

  // In prefetch mode the helper opens its own read descriptor.
  if(!session->state[0]) {
    ai_student_kv_name(name, session->worker);
    fd = open(name, O_RDONLY);
    if(fd < 0)
      return -1;
    session->state[KV_FD_SLOT] = fd;
  }
  session->state[KV_NEXT_SLOT] = 0;
  session->state[KV_PHASE_SLOT] = KV_READING;
  return 0;
}

int
ai_student_kv_restore(struct ai_session *session, int request,
                      struct kv_entry *kv, struct ai_io *io)
{
  char *bytes = (char *)kv;
  int remaining = AI_KV_FILE_BYTES;
  int n;

  if(!kv || !io || !kv_request_ready(session, KV_READING, request))
    return -1;

  while(remaining > 0) {
    n = read(session->state[KV_FD_SLOT], bytes, remaining);
    if(n <= 0) {
      session->state[KV_PHASE_SLOT] = KV_FAILED;
      return -1;
    }
    bytes += n;
    remaining -= n;
  }
  io->kv_read_bytes += AI_KV_FILE_BYTES;
  session->state[KV_NEXT_SLOT]++;
  return 0;
}

void
ai_student_kv_end(struct ai_session *session)
{
  char name[AI_STREAM_NAME_LEN];
  enum kv_phase phase = session->state[KV_PHASE_SLOT];

  if(phase == KV_UNINITIALIZED)
    return;
  if(session->state[KV_FD_SLOT] >= 0)
    close(session->state[KV_FD_SLOT]);
  if(phase != KV_IDLE) {
    ai_student_kv_name(name, session->worker);
    unlink(name);
  }
  session->state[KV_PHASE_SLOT] = KV_UNINITIALIZED;
  session->state[KV_FD_SLOT] = -1;
  session->state[KV_NEXT_SLOT] = 0;
}
