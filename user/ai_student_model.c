#include "kernel/types.h"
#include "kernel/fcntl.h"
#include "user/user.h"

#include "ai_student_impl.h"

struct model_cache {
  char blocks[AI_TOTAL_SHARDS][AI_SHARD_BYTES];
  uchar valid[AI_TOTAL_SHARDS];
};

static int
read_shard(uint family, uint shard, char *block)
{
  char name[AI_SHARD_NAME_LEN];
  int fd;
  int offset;

  ai_shard_name(name, family, shard);
  fd = open(name, O_RDONLY);
  if(fd < 0)
    return -1;

  offset = 0;
  while(offset < AI_SHARD_BYTES) {
    int n = read(fd, block + offset, AI_SHARD_BYTES - offset);
    if(n <= 0) {
      close(fd);
      return -1;
    }
    offset += n;
  }
  close(fd);

  for(offset = 0; offset < AI_SHARD_BYTES; offset++)
    if((uchar)block[offset] != ai_byte(family, shard, offset))
      return -1;
  return 0;
}

int
ai_student_model_begin(struct ai_session *session)
{
  struct model_cache *cache;

  if(session == 0 || session->memory != 0)
    return -1;
  cache = malloc(sizeof(*cache));
  if(cache == 0)
    return -1;

  memset(cache->valid, 0, sizeof(cache->valid));
  session->memory = cache;
  return 0;
}

int
ai_student_model_load(struct ai_session *session, uint family, uint shard,
                      char *block, struct ai_io *io)
{
  struct model_cache *cache;
  uint index;
  uint *read_bytes;

  if(session == 0 || session->memory == 0 || block == 0 || io == 0)
    return -1;
  if(family == AI_MODEL_FAMILY && shard < AI_MODEL_SHARDS) {
    index = shard;
    read_bytes = &io->model_read_bytes;
  } else if(family == AI_EMBED_FAMILY && shard < AI_EMBED_SHARDS) {
    index = AI_MODEL_SHARDS + shard;
    read_bytes = &io->embed_read_bytes;
  } else {
    return -1;
  }

  cache = session->memory;
  if(!cache->valid[index]) {
    if(read_shard(family, shard, cache->blocks[index]) < 0)
      return -1;
    cache->valid[index] = 1;
    *read_bytes += AI_SHARD_BYTES;
  }
  memmove(block, cache->blocks[index], AI_SHARD_BYTES);
  return 0;
}

void
ai_student_model_end(struct ai_session *session)
{
  if(session != 0 && session->memory != 0) {
    free(session->memory);
    session->memory = 0;
  }
}
