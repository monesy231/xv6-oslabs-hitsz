#include "vectorfs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { LINK_TARGET_CAPACITY = VECTORFS_TARGET_MAX + sizeof("../../documents/") };

struct scored_document {
    const char *source;
    double rate;
};

static int compare_scores(const void *left, const void *right)
{
    const struct scored_document *a = left;
    const struct scored_document *b = right;

    if (a->rate > b->rate) return -1;
    if (a->rate < b->rate) return 1;
    return strcmp(a->source, b->source);
}

int vectorfs_search(const char *query,
                    struct vectorfs_result results[VECTORFS_TOP_K], size_t *count)
{
    if (!query || !results || !count) return -EINVAL;
    *count = 0;

    struct vectorfs_document *documents = NULL;
    size_t document_count = 0;
    int ret = vectorfs_load_documents(&documents, &document_count);
    if (ret < 0) return ret;
    if (document_count == 0) {
        vectorfs_documents_free(documents, document_count);
        return 0;
    }

    float query_vector[VECTORFS_DIMENSION];
    ret = vectorfs_embed(query, strlen(query), query_vector);
    if (ret < 0) {
        vectorfs_documents_free(documents, document_count);
        return ret;
    }

    struct scored_document *scores = calloc(document_count, sizeof(*scores));
    if (!scores) {
        vectorfs_documents_free(documents, document_count);
        return -ENOMEM;
    }

    for (size_t i = 0; i < document_count; ++i) {
        scores[i].source = documents[i].relative_path;
        scores[i].rate = vectorfs_similarity(query_vector, documents[i].embedding);
    }
    qsort(scores, document_count, sizeof(*scores), compare_scores);

    const size_t top_count = document_count < VECTORFS_TOP_K ? document_count : VECTORFS_TOP_K;
    for (size_t i = 0; i < top_count; ++i) {
        size_t length = strlen(scores[i].source);
        if (length >= sizeof(results[i].source)) {
            ret = -ENAMETOOLONG;
            break;
        }
        memcpy(results[i].source, scores[i].source, length + 1);
        results[i].rate = scores[i].rate;
        results[i].rank = i;
    }
    if (ret == 0) *count = top_count;

    free(scores);
    vectorfs_documents_free(documents, document_count);
    return ret;
}

static int search_result_target(const char *query, double rate, size_t rank,
                                char *target, size_t capacity)
{
    const struct vectorfs_result *results = NULL;
    size_t count = 0;
    int ret = vectorfs_cache_get(query, &results, &count);
    if (ret < 0) return ret;
    if (rank >= count) return -ENOENT;

    char expected_name[VECTORFS_RESULT_NAME_MAX];
    ret = vectorfs_result_name(&results[rank], expected_name, sizeof(expected_name));
    if (ret < 0) return ret;

    char requested_name[VECTORFS_RESULT_NAME_MAX];
    snprintf(requested_name, sizeof(requested_name), "%.6f__%02zu", rate, rank);
    if (strcmp(requested_name, expected_name) != 0) return -ENOENT;

    return vectorfs_result_target(&results[rank], target, capacity);
}

int vectorfs_getattr(const char *path, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    char *query = NULL;
    double rate;
    size_t rank;
    int kind = vectorfs_parse_path(path, &query, &rate, &rank);
    if (kind < 0) return kind;

    int ret = 0;
    if (kind == 2) {
        char target[LINK_TARGET_CAPACITY];
        ret = search_result_target(query, rate, rank, target, sizeof(target));
        if (ret == 0) {
            st->st_mode = S_IFLNK | 0777;
            st->st_nlink = 1;
            st->st_size = (off_t)strlen(target);
        }
    } else {
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 2;
    }

    free(query);
    return ret;
}

int vectorfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                     off_t offset, struct fuse_file_info *fi)
{
    (void)fi;
    if (offset < 0) return -EINVAL;

    char *query = NULL;
    double rate;
    size_t rank;
    int kind = vectorfs_parse_path(path, &query, &rate, &rank);
    if (kind < 0) return kind;

    const struct vectorfs_result *results = NULL;
    size_t count = 0;
    int ret = 0;
    if (kind == 2) ret = -ENOTDIR;
    if (kind == 1) ret = vectorfs_cache_get(query, &results, &count);
    free(query);
    if (ret < 0) return ret;

    const char *dots[] = {".", ".."};
    for (off_t i = offset; i < (off_t)count + 2; ++i) {
        char name[VECTORFS_RESULT_NAME_MAX];
        const char *entry;
        if (i < 2) {
            entry = dots[i];
        } else {
            ret = vectorfs_result_name(&results[i - 2], name, sizeof(name));
            if (ret < 0) return ret;
            entry = name;
        }
        if (filler(buf, entry, NULL, i + 1)) break;
    }
    return 0;
}

int vectorfs_readlink(const char *path, char *buf, size_t size)
{
    if (!buf || size == 0) return -EINVAL;

    char *query = NULL;
    double rate;
    size_t rank;
    int kind = vectorfs_parse_path(path, &query, &rate, &rank);
    if (kind < 0) return kind;

    char target[LINK_TARGET_CAPACITY];
    int ret = kind == 2 ? search_result_target(query, rate, rank, target, sizeof(target)) : -EINVAL;
    free(query);
    if (ret < 0) return ret;

    size_t length = strlen(target);
    if (length >= size) length = size - 1;
    memcpy(buf, target, length);
    buf[length] = '\0';
    return 0;
}
