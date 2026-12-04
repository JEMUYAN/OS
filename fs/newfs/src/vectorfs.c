#include "vectorfs.h"
#include "bonus.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int vectorfs_search(const char *query,
                    struct vectorfs_result results[VECTORFS_TOP_K], size_t *count)
{
    float query_vector[VECTORFS_DIMENSION];
    CHECK(vectorfs_embed(query, strlen(query), query_vector));
    struct vectorfs_document *documents;
    size_t document_count;
    CHECK(vectorfs_load_documents(&documents, &document_count));
    *count = 0;
    for (size_t i = 0; i < document_count; ++i) {
        const char *path = documents[i].relative_path;
        if (strlen(path) >= sizeof(results[0].source)) {
            vectorfs_documents_free(documents, document_count);
            return -ENAMETOOLONG;
        }
        double rate = vectorfs_similarity(query_vector, documents[i].embedding);
        size_t place = 0;
        while (place < *count &&
               (results[place].rate > rate ||
                (results[place].rate == rate && strcmp(results[place].source, path) <= 0)))
            ++place;
        if (place == VECTORFS_TOP_K)
            continue;
        if (*count < VECTORFS_TOP_K)
            ++*count;
        memmove(&results[place + 1], &results[place],
                (*count - place - 1) * sizeof(results[0]));
        results[place].rate = rate;
        strcpy(results[place].source, path);
    }
    for (size_t i = 0; i < *count; ++i)
        results[i].rank = i;
    vectorfs_documents_free(documents, document_count);
    return 0;
}

static int parse(const char *path, char **query, size_t *rank)
{
    double score;
    return vectorfs_parse_path(path, query, &score, rank);
}

static int result_target(const char *path, const char *query, size_t rank,
                         char target[VECTORFS_TARGET_MAX])
{
    const struct vectorfs_result *results;
    size_t count;
    CHECK(vectorfs_cache_get(query, &results, &count));
    if (rank >= count)
        return -ENOENT;
    char name[VECTORFS_RESULT_NAME_MAX];
    CHECK(vectorfs_result_name(&results[rank], name, sizeof(name)));
    const char *end = path + strlen(path);
    while (end > path && end[-1] == '/')
        --end;
    const char *start = end;
    while (start > path && start[-1] != '/')
        --start;
    if (strlen(name) != (size_t)(end - start) || memcmp(start, name, end - start))
        return -ENOENT;
    return vectorfs_result_target(&results[rank], target, VECTORFS_TARGET_MAX);
}

int vectorfs_getattr(const char *path, struct stat *st)
{
    char *query = NULL;
    size_t rank;
    int kind = parse(path, &query, &rank);
    if (kind < 0)
        return kind;
    memset(st, 0, sizeof(*st));
    st->st_uid = getuid();
    st->st_gid = getgid();
    int status = 0;
    if (kind < 2) {
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 2;
    } else {
        char target[VECTORFS_TARGET_MAX];
        status = result_target(path, query, rank, target);
        if (status == 0) {
            st->st_mode = S_IFLNK | 0777;
            st->st_nlink = 1;
            st->st_size = strlen(target);
        }
    }
    free(query);
    return status;
}

int vectorfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                     off_t offset, struct fuse_file_info *fi)
{
    (void)fi;
    if (offset < 0)
        return -EINVAL;
    char *query = NULL;
    size_t rank;
    int kind = parse(path, &query, &rank);
    if (kind < 0)
        return kind;
    const struct vectorfs_result *results = NULL;
    size_t count = 0;
    int status = kind == 2 ? -ENOTDIR : 0;
    if (kind == 1)
        status = vectorfs_cache_get(query, &results, &count);
    free(query);
    CHECK(status);

    for (size_t i = offset; i < count + 2; ++i) {
        char result[VECTORFS_RESULT_NAME_MAX];
        const char *name;
        if (i < 2) {
            name = i == 0 ? "." : "..";
        } else {
            CHECK(vectorfs_result_name(&results[i - 2], result, sizeof(result)));
            name = result;
        }
        if (filler(buf, name, NULL, i + 1))
            break;
    }
    return 0;
}

int vectorfs_readlink(const char *path, char *buffer, size_t size)
{
    if (!buffer || !size)
        return -EINVAL;
    char *query = NULL;
    size_t rank;
    int kind = parse(path, &query, &rank);
    if (kind < 0)
        return kind;
    char target[VECTORFS_TARGET_MAX];
    int status = kind == 2 ? result_target(path, query, rank, target) : -EINVAL;
    free(query);
    CHECK(status);
    size_t length = strlen(target);
    if (length >= size)
        length = size - 1;
    memcpy(buffer, target, length);
    buffer[length] = '\0';
    return 0;
}
