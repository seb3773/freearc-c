#include "mem_file.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

struct MemFile {
    std::string name;
    unsigned long long pos;
    bool can_read;
    bool can_write;
    int eof_flag;
    int err_flag;
};

namespace {

std::map<std::string, std::vector<unsigned char> > g_files;
unsigned long long g_vf_max_write = 0;

std::vector<unsigned char>* lookup(const std::string& name) {
    std::map<std::string, std::vector<unsigned char> >::iterator it = g_files.find(name);
    if (it == g_files.end()) return NULL;
    return &it->second;
}

bool mode_has(const char* mode, char bit) {
    if (!mode) return false;
    for (const char* p = mode; *p; ++p) {
        if (*p == bit) return true;
    }
    return false;
}

}  // namespace

void vf_reset_storage() {
    g_files.clear();
    g_vf_max_write = 0;
}

void vf_set_max_write(unsigned long long max_bytes) {
    g_vf_max_write = max_bytes;
}

void vf_store(const char* path, const unsigned char* data, size_t size) {
    std::vector<unsigned char>& dst = g_files[path ? path : ""];
    dst.assign(data, data + size);
}

bool vf_load(const char* path, unsigned char** data, size_t* size) {
    if (!data || !size) return false;
    *data = NULL;
    *size = 0;
    std::vector<unsigned char>* src = lookup(path ? path : "");
    if (!src) return false;
    *size = src->size();
    *data = new unsigned char[*size ? *size : 1];
    if (*size) std::memcpy(*data, src->data(), *size);
    return true;
}

int vf_exists(const char* path) {
    return lookup(path ? path : "") != NULL;
}

long long vf_filesize64(const char* path) {
    std::vector<unsigned char>* src = lookup(path ? path : "");
    if (!src) return 0;
    return (long long)src->size();
}

int vf_remove(const char* path) {
    if (!path) return -1;
    g_files.erase(path);
    return 0;
}

MemFile* vf_open(const char* path, const char* mode) {
    if (!path || !mode) return NULL;
    const bool plus = mode_has(mode, '+');
    const bool read = mode_has(mode, 'r') || plus;
    const bool write = mode_has(mode, 'w') || mode_has(mode, 'a') || plus;
    const bool trunc = mode_has(mode, 'w');
    const bool append = mode_has(mode, 'a');

    std::vector<unsigned char>* src = lookup(path);
    if (!src) {
        if (!write) return NULL;
        src = &g_files[path];
    } else if (trunc) {
        src->clear();
    }

    MemFile* file = new MemFile();
    file->name = path;
    file->pos = append ? src->size() : 0;
    file->can_read = read || !write;
    file->can_write = write;
    file->eof_flag = 0;
    file->err_flag = 0;
    if (mode_has(mode, 'r') && !plus) {
        file->can_write = false;
        file->can_read = true;
    }
    if ((mode_has(mode, 'w') || mode_has(mode, 'a')) && !plus) {
        file->can_read = false;
        file->can_write = true;
    }
    return file;
}

int vf_close(MemFile* file) {
    delete file;
    return 0;
}

static std::vector<unsigned char>* blob(MemFile* file) {
    if (!file) return NULL;
    return lookup(file->name);
}

size_t vf_read(void* ptr, size_t size, size_t count, MemFile* file) {
    if (!file || !file->can_read || !ptr) {
        if (file) file->err_flag = 1;
        return 0;
    }
    if (size == 0 || count == 0) return 0;
    std::vector<unsigned char>* src = blob(file);
    if (!src) {
        file->eof_flag = 1;
        return 0;
    }
    unsigned long long avail = 0;
    if (file->pos < src->size()) avail = src->size() - file->pos;
    unsigned long long want = (unsigned long long)size * (unsigned long long)count;
    unsigned long long n = want < avail ? want : avail;
    n -= n % size;
    if (n == 0) {
        file->eof_flag = 1;
        return 0;
    }
    std::memcpy(ptr, src->data() + file->pos, (size_t)n);
    file->pos += n;
    if (file->pos >= src->size()) file->eof_flag = 1;
    return (size_t)(n / size);
}

size_t vf_write(const void* ptr, size_t size, size_t count, MemFile* file) {
    if (!file || !file->can_write) {
        if (file) file->err_flag = 1;
        return 0;
    }
    if (size == 0 || count == 0) return 0;
    std::vector<unsigned char>* dst = blob(file);
    if (!dst) {
        dst = &g_files[file->name];
    }
    unsigned long long n = (unsigned long long)size * (unsigned long long)count;
    unsigned long long end = file->pos + n;
    if (size > 0 && count > (unsigned long long)-1 / size) {
        file->err_flag = 1;
        return 0;
    }
    if (end < file->pos || (g_vf_max_write > 0 && end > g_vf_max_write)) {
        file->err_flag = 1;
        return 0;
    }
    if (end > dst->size()) dst->resize((size_t)end, 0);
    if (ptr && n) std::memcpy(dst->data() + file->pos, ptr, (size_t)n);
    file->pos = end;
    file->eof_flag = 0;
    return count;
}

int vf_seek64(MemFile* file, unsigned long long pos) {
    if (!file) return -1;
    file->pos = pos;
    file->eof_flag = 0;
    return 0;
}

unsigned long long vf_tell64(MemFile* file) {
    if (!file) return 0;
    return file->pos;
}

unsigned long long vf_length(MemFile* file) {
    std::vector<unsigned char>* src = blob(file);
    if (!src) return 0;
    return src->size();
}

int vf_getc(MemFile* file) {
    unsigned char ch = 0;
    if (vf_read(&ch, 1, 1, file) != 1) return EOF;
    return ch;
}

int vf_putc(int ch, MemFile* file) {
    unsigned char c = (unsigned char)ch;
    if (vf_write(&c, 1, 1, file) != 1) return EOF;
    return c;
}

int vf_eof(MemFile* file) {
    return file && file->eof_flag;
}

int vf_error(MemFile* file) {
    return file && file->err_flag;
}

int vf_flush(MemFile* file) {
    (void)file;
    return 0;
}

int vf_truncate(MemFile* file, unsigned long long size) {
    std::vector<unsigned char>* src = blob(file);
    if (!file || !src) return -1;
    src->resize((size_t)size, 0);
    if (file->pos > size) file->pos = size;
    return 0;
}

int vf_printf(MemFile* file, const char* fmt, ...) {
    if (!file || !fmt) return -1;
    char stack[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(stack, sizeof(stack), fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n < sizeof(stack)) {
        vf_write(stack, 1, (size_t)n, file);
        return n;
    }
    std::vector<char> buf((size_t)n + 1);
    va_start(ap, fmt);
    std::vsnprintf(buf.data(), buf.size(), fmt, ap);
    va_end(ap);
    vf_write(buf.data(), 1, (size_t)n, file);
    return n;
}
