#include "./header/fileLib.h"
#include "./header/utils.h"

#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <fcntl.h>
#include <malloc.h>
#include <stdbool.h>
#include <sys/stat.h>
#ifndef RETROM_WEB_HOST
#include <zlib.h>
#endif
#include <unistd.h>

#ifdef RETROM_WEB_HOST
/*
 * MTK / Spreadtrum Mythroad targets use case-insensitive FAT filesystems with '\' or '/' separators.
 * Emscripten MEMFS is case-sensitive POSIX, so resolve existing paths case-insensitively when an
 * exact lookup misses (fast O(1) access() check first).
 */
static const char *resolve_mrp_path(const char *raw, char *out, size_t out_cap) {
    if (!raw || !raw[0] || out_cap < 4) {
        return raw;
    }
    char norm[512];
    size_t nlen = 0;
    for (size_t i = 0; raw[i] != '\0' && nlen + 1 < sizeof(norm); i++) {
        char c = (raw[i] == '\\') ? '/' : raw[i];
        if (c == '/' && nlen > 0 && norm[nlen - 1] == '/') {
            continue;
        }
        norm[nlen++] = c;
    }
    norm[nlen] = '\0';
    if (access(norm, F_OK) == 0) {
        snprintf(out, out_cap, "%s", norm);
        return out;
    }

    size_t out_len = 0;
    size_t pos = 0;
    if (norm[0] == '/') {
        out[out_len++] = '/';
        out[out_len] = '\0';
        pos = 1;
    } else {
        out[0] = '\0';
    }

    while (pos < nlen) {
        size_t start = pos;
        while (pos < nlen && norm[pos] != '/') {
            pos++;
        }
        size_t comp_len = pos - start;
        if (pos < nlen && norm[pos] == '/') {
            pos++;
        }
        if (comp_len == 0) {
            continue;
        }
        char comp[256];
        if (comp_len >= sizeof(comp)) {
            snprintf(out, out_cap, "%s", norm);
            return out;
        }
        memcpy(comp, norm + start, comp_len);
        comp[comp_len] = '\0';

        char candidate[512];
        int cw;
        if (out_len == 0) {
            cw = snprintf(candidate, sizeof(candidate), "%s", comp);
        } else if (out[out_len - 1] == '/') {
            cw = snprintf(candidate, sizeof(candidate), "%s%s", out, comp);
        } else {
            cw = snprintf(candidate, sizeof(candidate), "%s/%s", out, comp);
        }
        if (cw < 0 || (size_t)cw >= sizeof(candidate) || (size_t)cw >= out_cap) {
            snprintf(out, out_cap, "%s", norm);
            return out;
        }

        if (access(candidate, F_OK) == 0) {
            memcpy(out, candidate, (size_t)cw + 1);
            out_len = (size_t)cw;
            continue;
        }

        const char *dir_to_scan = (out_len == 0) ? "." : out;
        DIR *d = opendir(dir_to_scan);
        bool matched = false;
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (strcasecmp(ent->d_name, comp) == 0) {
                    int mw;
                    if (out_len == 0) {
                        mw = snprintf(candidate, sizeof(candidate), "%s", ent->d_name);
                    } else if (out[out_len - 1] == '/') {
                        mw = snprintf(candidate, sizeof(candidate), "%s%s", out, ent->d_name);
                    } else {
                        mw = snprintf(candidate, sizeof(candidate), "%s/%s", out, ent->d_name);
                    }
                    if (mw >= 0 && (size_t)mw < sizeof(candidate) && (size_t)mw < out_cap) {
                        memcpy(out, candidate, (size_t)mw + 1);
                        out_len = (size_t)mw;
                        matched = true;
                    }
                    break;
                }
            }
            closedir(d);
        }
        if (!matched) {
            memcpy(out, candidate, (size_t)cw + 1);
            out_len = (size_t)cw;
        }
    }
    return out;
}
#endif

// mrc_open需要返回0表示失败
static struct rb_root filef_map = RB_ROOT;
static uint32_t filef_count = 0;

// mrc_findStart需要返回-1表示失败
static struct rb_root dirf_map = RB_ROOT;
static uint32_t dirf_count = 0;

int32_t my_open(const char *filename, uint32_t mode) {
    int f;
    int new_mode = 0;

    if (mode & MR_FILE_RDONLY) new_mode = O_RDONLY;
    if (mode & MR_FILE_WRONLY) new_mode = O_WRONLY;
    if (mode & MR_FILE_RDWR) new_mode = O_RDWR;
    if (mode & MR_FILE_CREATE) new_mode |= O_CREAT;

#ifdef _WIN32
    new_mode |= O_RAW;
#endif

#ifdef RETROM_WEB_HOST
    char resolved[512];
    filename = resolve_mrp_path(filename, resolved, sizeof(resolved));
#endif
    f = open((char *)filename, new_mode, S_IRWXU | S_IRWXG | S_IRWXO);
    if (f == -1) {
        return 0;
    }

    filef_count++;
    uIntMap *obj = malloc(sizeof(uIntMap));
    obj->key = filef_count;
    obj->data = (void *)f;
    uIntMap_insert(&filef_map, obj);
    return filef_count;
}

int32_t my_close(int32_t f) {
    uIntMap *obj = uIntMap_delete(&filef_map, f);
    if (obj == NULL) {
        return MR_FAILED;
    }
    if (f == filef_count) {
        filef_count--;
    }
    int fh = (int)obj->data;
    free(obj);
    if (close(fh) != 0) {
        return MR_FAILED;
    }
    return MR_SUCCESS;
}

int32_t my_tell(int32_t f) {
    uIntMap *obj = uIntMap_search(&filef_map, f);
    if (obj == NULL) {
        return MR_FAILED;
    }
    off_t cur = lseek((int)obj->data, 0, SEEK_CUR);
    if (cur < 0) {
        return MR_FAILED;
    }
    return (int32_t)cur;
}

int32_t my_seek(int32_t f, int32_t pos, int method) {
    uIntMap *obj = uIntMap_search(&filef_map, f);
    if (obj == NULL) {
        return MR_FAILED;
    }
    off_t ret = lseek((int)obj->data, (off_t)pos, method);
    if (ret == -1) {
        return MR_FAILED;
    }
    return MR_SUCCESS;
}

int32_t my_read(int32_t f, void *p, uint32_t l) {
    uIntMap *obj = uIntMap_search(&filef_map, f);
    if (obj == NULL) {
        return MR_FAILED;
    }
    int32_t readnum = read((int)obj->data, p, (size_t)l);
    if (readnum == -1) {
        return MR_FAILED;
    }
    return readnum;
}

int32_t my_write(int32_t f, void *p, uint32_t l) {
    uIntMap *obj = uIntMap_search(&filef_map, f);
    if (obj == NULL) {
        return MR_FAILED;
    }
    int32_t writenum = write((int)obj->data, p, (size_t)l);
    if (writenum == -1) {
        return MR_FAILED;
    }
    return writenum;
}

int32_t my_rename(const char *oldname, const char *newname) {
#ifdef RETROM_WEB_HOST
    char old_resolved[512];
    char new_resolved[512];
    oldname = resolve_mrp_path(oldname, old_resolved, sizeof(old_resolved));
    newname = resolve_mrp_path(newname, new_resolved, sizeof(new_resolved));
#endif
    int ret = rename(oldname, newname);
    if (ret != 0) {
        return MR_FAILED;
    }
    return MR_SUCCESS;
}

int32_t my_remove(const char *filename) {
#ifdef RETROM_WEB_HOST
    char resolved[512];
    filename = resolve_mrp_path(filename, resolved, sizeof(resolved));
#endif
    int ret = remove(filename);
    if (ret != 0) {
        return MR_FAILED;
    }
    return MR_SUCCESS;
}

int32_t my_getLen(const char *filename) {
#ifdef RETROM_WEB_HOST
    char resolved[512];
    filename = resolve_mrp_path(filename, resolved, sizeof(resolved));
#endif
    struct stat s1;
    int ret = stat(filename, &s1);
    if (ret != 0)
        return -1;
    return s1.st_size;
}

int32_t my_mkDir(const char *name) {
#ifdef RETROM_WEB_HOST
    char resolved[512];
    name = resolve_mrp_path(name, resolved, sizeof(resolved));
#endif
    int ret;
    if (access(name, F_OK) == 0) {  //检测是否已存在
        goto ok;
    }
#ifndef _WIN32
    ret = mkdir(name, S_IRWXU | S_IRWXG | S_IRWXO);
#else
    ret = mkdir(name);
#endif
    if (ret != 0) {
        return MR_FAILED;
    }
ok:
    return MR_SUCCESS;
}

int32_t my_rmDir(const char *name) {
#ifdef RETROM_WEB_HOST
    char resolved[512];
    name = resolve_mrp_path(name, resolved, sizeof(resolved));
#endif
    int ret = rmdir(name);
    if (ret != 0) {
        return MR_FAILED;
    }
    return MR_SUCCESS;
}

int32_t my_info(const char *filename) {
#ifdef RETROM_WEB_HOST
    char resolved[512];
    filename = resolve_mrp_path(filename, resolved, sizeof(resolved));
#endif
    struct stat s1;
    int ret = stat(filename, &s1);

    if (ret != 0) {
        return MR_IS_INVALID;
    }
    if (s1.st_mode & S_IFDIR) {
        return MR_IS_DIR;
    } else if (s1.st_mode & S_IFREG) {
        return MR_IS_FILE;
    }
    return MR_IS_INVALID;
}

int32_t my_opendir(const char *name) {
#ifdef RETROM_WEB_HOST
    char resolved[512];
    name = resolve_mrp_path(name, resolved, sizeof(resolved));
#endif
    DIR *pDir = opendir(name);
    if (pDir != NULL) {
        dirf_count++;
        uIntMap *obj = malloc(sizeof(uIntMap));
        obj->key = dirf_count;
        obj->data = (void *)pDir;
        uIntMap_insert(&dirf_map, obj);
        return dirf_count;
    }
    return MR_FAILED;
}

char *my_readdir(int32_t f) {
    uIntMap *obj = uIntMap_search(&dirf_map, f);
    if (obj == NULL) {
        return NULL;
    }
    struct dirent *pDt = readdir((DIR *)obj->data); // 手册说返回的内存可能是静态分配的，不要尝试free()
    if (pDt != NULL) {
        return pDt->d_name;
    }
    return NULL;
}

int32_t my_closedir(int32_t f) {
    uIntMap *obj = uIntMap_delete(&dirf_map, f);
    if (obj == NULL) {
        return MR_FAILED;
    }
    if (f == dirf_count) {
        dirf_count--;
    }
    DIR *pDir = (DIR *)obj->data;
    free(obj);
    if (closedir(pDir) != 0) {
        return MR_FAILED;
    }
    return MR_SUCCESS;
}

void writeFile(const char *filename, void *data, uint32 length) {
    int fh = my_open(filename, MR_FILE_CREATE | MR_FILE_RDWR);
    int32_t wLen = 0;
    char *ptr = (char *)data;
    do {
        ptr += wLen;
        wLen = my_write(fh, ptr, length < 1000 ? length : 1000);
        if (wLen == MR_FAILED) {
            break;
        }
        length -= wLen;
    } while (length > 0);
    my_close(fh);
}

char *readFile(const char *filename) {
    int32_t len = my_getLen(filename);
    char *p = malloc(len);
    if (p == NULL) {
        return NULL;
    }
    int32_t fh = my_open(filename, MR_FILE_RDONLY);
    if (fh) {
        int32_t rLen = 0;
        char *ptr = p;
        do {
            ptr += rLen;
            rLen = my_read(fh, ptr, len);
            if (rLen == MR_FAILED) {
                free(p);
                return NULL;
            }
            len -= rLen;
        } while (len > 0);
        my_close(fh);
        return p;
    }
    free(p);
    return NULL;
}

void fileLib_shutdown(void) {
    struct rb_node *node;
    while ((node = rb_first(&filef_map)) != NULL) {
        uIntMap *obj = rb_entry(node, uIntMap, node);
        rb_erase(node, &filef_map);
        close((int)(intptr_t)obj->data);
        free(obj);
    }
    filef_count = 0;

    while ((node = rb_first(&dirf_map)) != NULL) {
        uIntMap *obj = rb_entry(node, uIntMap, node);
        rb_erase(node, &dirf_map);
        closedir((DIR *)obj->data);
        free(obj);
    }
    dirf_count = 0;
}
