#pragma once

#include <atomic>
#include <string>
#include <vector>
#include <deque>
#include <unordered_set>
#include <errno.h>
#include "Compression/LZMA/Windows/Thread.h"
#include "Compression/LZMA/Windows/Synchronization.h"
#ifdef FREEARC_SFX
#include "SfxEmbedCls.h"
#endif
#include "FpmHost.h"

void ppmd_release_thread_arenas(void);

static inline bool is_path_sep (char c)
{
  return is_path_sep_char(c);
}

// Bounded thread-safe cache of directories whose parent chain is already created on disk.
class DirCreateCache
{
  NWindows::NSynchronization::CCriticalSection cs;
  std::unordered_set<std::string> dirs;
  size_t base_dir_len;

  static std::string parent_dir (const char *path)
  {
    if (!path) return std::string();
    const char *last_sep = NULL;
    for (const char *p = path; *p; p++) {
      if (*p == '/' || *p == '\\')
        last_sep = p;
    }
    if (!last_sep || last_sep == path) return std::string();
    return std::string(path, (size_t)(last_sep - path));
  }

public:
  DirCreateCache() : base_dir_len(0) {}

  void set_base_dir (const char *bdir)
  {
    NWindows::NSynchronization::CCriticalSectionLock lock(cs);
    dirs.clear();
    if (!bdir || !bdir[0]) {
      base_dir_len = 0;
    } else {
      size_t len = strlen(bdir);
      if (!is_path_sep(bdir[len - 1])) len++;
      base_dir_len = len;
    }
  }

  void clear()
  {
    NWindows::NSynchronization::CCriticalSectionLock lock(cs);
    dirs.clear();
  }

  void invalidate (const char *path)
  {
    if (!path || !path[0]) return;
    NWindows::NSynchronization::CCriticalSectionLock lock(cs);
    std::string target(path);
    for (std::unordered_set<std::string>::iterator it = dirs.begin(); it != dirs.end(); ) {
      if (*it == target ||
          (it->size() > target.size() && it->compare(0, target.size(), target) == 0 && is_path_sep((*it)[target.size()])))
        it = dirs.erase(it);
      else
        ++it;
    }
  }

  void mark_created (const char *dirpath)
  {
    if (!dirpath || !dirpath[0]) return;
    NWindows::NSynchronization::CCriticalSectionLock lock(cs);
    if (dirs.size() < 32768)
      dirs.insert(std::string(dirpath));
  }

  bool ensure_parent (const char *filepath)
  {
    std::string dir = parent_dir(filepath);
    if (dir.empty()) return true;
    {
      NWindows::NSynchronization::CCriticalSectionLock lock(cs);
      if (dirs.find(dir) != dirs.end())
        return true;
    }
    if (path_has_symlink_component(dir.c_str(), base_dir_len, true))
      return false;
    BuildPathTo((FILENAME)filepath);
    if (path_has_symlink_component(dir.c_str(), base_dir_len, true))
      return false;
    NWindows::NSynchronization::CCriticalSectionLock lock(cs);
    if (dirs.size() < 32768)
      dirs.insert(dir);
    return true;
  }
};

static inline int safe_open_write_async (DirCreateCache *dir_cache, const char *p, std::string &err_out)
{
  if (!dir_cache->ensure_parent(p)) {
    err_out = std::string("ERROR: unsafe symlink path ") + p;
    return -1;
  }
  if (is_link_path(p)) {
    err_out = std::string("ERROR: refusing to overwrite symlink ") + p;
    return -1;
  }
  int fd = -1;
#ifdef FREEARC_WIN
  {
    WinUtf16Buf wfn(p);
    fd = ::_wopen(wfn, O_WRONLY | O_BINARY | O_CREAT | O_TRUNC, S_IREAD | S_IWRITE);
    if (fd < 0 && dir_cache->ensure_parent(p)) {
      fd = ::_wopen(wfn, O_WRONLY | O_BINARY | O_CREAT | O_TRUNC, S_IREAD | S_IWRITE);
    }
  }
#else
  fd = ::open(p, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, S_IREAD | S_IWRITE);
  if (fd < 0 && errno != ELOOP && dir_cache->ensure_parent(p)) {
    fd = ::open(p, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, S_IREAD | S_IWRITE);
  }
#endif
  if (fd < 0)
    err_out = std::string("ERROR: can't open file ") + p;
  return fd;
}

static inline bool write_fd_all (int fd, const char *buf, int size)
{
  int off = 0;
  while (off < size) {
#ifdef FREEARC_WIN
    int n = ::_write(fd, buf + off, (unsigned int)(size - off));
#else
    ssize_t n = ::write(fd, buf + off, (size_t)(size - off));
#endif
    if (n <= 0) {
#ifndef _WIN32
      if (n < 0 && errno == EINTR) continue;
#endif
      return false;
    }
    off += (int)n;
  }
  return true;
}

static inline void unlink_path_async (const char *p)
{
  if (!p || !*p) return;
#ifdef FREEARC_WIN
  WinUtf16Buf wfn(p);
  ::_wunlink(wfn);
#else
  ::unlink(p);
#endif
}

static inline bool finish_fd_async (int fd, const char *p, time_t mtime, unsigned int mode, bool apply_mode, std::string &err_out)
{
  bool dt_done = ::SetFileDateTimeHandle(fd, mtime);
#ifndef _WIN32
  bool mode_done = !apply_mode || (::fchmod(fd, mode & 0777) == 0);
#endif
  if (::close(fd) != 0) {
    err_out = std::string("ERROR: file close failed: ") + p;
    return false;
  }
  if (!dt_done) ::SetFileDateTime((CFILENAME)p, mtime);
#ifndef _WIN32
  if (apply_mode && !mode_done) ::chmod(p, mode & 0777);
#endif
  return true;
}

// Bounded multi-worker pool decoupling small-file create+write+CRC+mtime+close from decompressors.
class AsyncWriterPool
{
  struct Job {
    std::string  path;
    char        *buf;
    int          size;
    time_t       mtime;
    unsigned int mode;
    bool         apply_mode;
    bool         check_crc;
    CRC          expected_crc;
  };

  DirCreateCache *dir_cache;
  NWindows::NSynchronization::CCriticalSection cs;
  NWindows::NSynchronization::CManualResetEvent work_ev;
  NWindows::NSynchronization::CManualResetEvent space_ev;
  NWindows::NSynchronization::CManualResetEvent idle_ev;
  std::vector<NWindows::CThread> threads;
  std::deque<Job*> jobs;
  size_t queued_bytes;
  size_t active_or_queued;
  size_t max_bytes;
  size_t max_jobs;
  bool   started;
  bool   shutdown;
  bool   has_error;
  int    error_code;
  std::string error_msg;

  void record_error (const std::string &msg, int code = FREEARC_ERRCODE_WRITE)
  {
    NWindows::NSynchronization::CCriticalSectionLock lock(cs);
    if (!has_error) {
      has_error = true;
      error_code = code;
      error_msg = msg;
    }
    space_ev.Set();
  }

  void execute_job (Job *job)
  {
    if (job->check_crc) {
      CRC actual = (job->size > 0) ? (UpdateCRC(job->buf, job->size, INIT_CRC) ^ INIT_CRC) : 0;
      if (actual != job->expected_crc) {
        record_error(std::string("ERROR: file ") + job->path + " failed CRC check", FREEARC_ERRCODE_BAD_COMPRESSED_DATA);
        return;
      }
    }
    std::string err;
    int fd = safe_open_write_async(dir_cache, job->path.c_str(), err);
    if (fd < 0) {
      record_error(err, FREEARC_ERRCODE_WRITE);
      return;
    }
    if (!write_fd_all(fd, job->buf, job->size)) {
      ::close(fd);
      unlink_path_async(job->path.c_str());
      record_error(std::string("ERROR: file write failed: ") + job->path, FREEARC_ERRCODE_WRITE);
      return;
    }
    if (!finish_fd_async(fd, job->path.c_str(), job->mtime, job->mode, job->apply_mode, err)) {
      unlink_path_async(job->path.c_str());
      record_error(err, FREEARC_ERRCODE_WRITE);
      return;
    }
  }

  static DWORD WINAPI worker_entry (void *arg)
  {
    ((AsyncWriterPool*)arg)->worker_loop();
    return 0;
  }

  void worker_loop()
  {
    for (;;) {
      Job *job = NULL;
      cs.Enter();
      if (!jobs.empty()) {
        job = jobs.front();
        jobs.pop_front();
        if (jobs.empty() && !shutdown)
          work_ev.Reset();
        cs.Leave();
      } else if (shutdown) {
        work_ev.Set();
        cs.Leave();
        break;
      } else {
        work_ev.Reset();
        cs.Leave();
        work_ev.Lock();
        continue;
      }

      execute_job(job);

      size_t sz = (size_t)job->size;
      free(job->buf);
      delete job;

      cs.Enter();
      queued_bytes -= sz;
      active_or_queued--;
      if (queued_bytes < max_bytes && jobs.size() < max_jobs)
        space_ev.Set();
      if (active_or_queued == 0)
        idle_ev.Set();
      cs.Leave();
    }
  }

public:
  enum { MAX_ASYNC_FILE_SIZE = 512 * 1024 };

  explicit AsyncWriterPool (DirCreateCache *_dir_cache)
    : dir_cache(_dir_cache), work_ev(false), space_ev(true), idle_ev(true),
      queued_bytes(0), active_or_queued(0),
      max_bytes(64 * 1024 * 1024), max_jobs(4096),
      started(false), shutdown(false), has_error(false),
      error_code(FREEARC_ERRCODE_WRITE) {}

  ~AsyncWriterPool() { stop(); }

  bool is_started() const { return started; }
  void start (int num_workers)
  {
    if (started || num_workers <= 0) return;
    UpdateCRC((void*)"", 1, INIT_CRC);
    started = true;
    shutdown = false;
    threads.resize(num_workers);
    int created = 0;
    for (int i = 0; i < num_workers; i++) {
      if (threads[i].Create(worker_entry, this))
        created++;
      else
        threads[i].Close();
    }
    if (created == 0) {
      threads.clear();
      started = false;
    }
  }

  void stop()
  {
    if (!started) return;
    wait_empty();
    cs.Enter();
    shutdown = true;
    work_ev.Set();
    space_ev.Set();
    cs.Leave();
    for (size_t i = 0; i < threads.size(); i++) {
      threads[i].Wait();
      threads[i].Close();
    }
    threads.clear();
    while (!jobs.empty()) {
      Job *j = jobs.front();
      jobs.pop_front();
      free(j->buf);
      delete j;
    }
    started = false;
  }

  bool enqueue (const char *path, char *buf, int size, time_t mtime, unsigned int mode, bool apply_mode,
                bool check_crc = false, CRC expected_crc = 0)
  {
    Job *job = new (std::nothrow) Job();
    if (!job) {
      record_error("ERROR: out of memory", FREEARC_ERRCODE_NOT_ENOUGH_MEMORY);
      return false;
    }
    job->path = path;
    job->buf = buf;
    job->size = size;
    job->mtime = mtime;
    job->mode = mode;
    job->apply_mode = apply_mode;
    job->check_crc = check_crc;
    job->expected_crc = expected_crc;

    for (;;) {
      cs.Enter();
      if (has_error || shutdown) {
        cs.Leave();
        free(job->buf);
        delete job;
        return false;
      }
      if ((queued_bytes + (size_t)size <= max_bytes && jobs.size() < max_jobs) || jobs.empty()) {
        jobs.push_back(job);
        queued_bytes += (size_t)size;
        active_or_queued++;
        idle_ev.Reset();
        if (queued_bytes >= max_bytes || jobs.size() >= max_jobs)
          space_ev.Reset();
        work_ev.Set();
        cs.Leave();
        return true;
      }
      space_ev.Reset();
      cs.Leave();
      space_ev.Lock();
    }
  }

  bool wait_empty (std::string *out_err = NULL, int *out_code = NULL)
  {
    if (!started) {
      if (has_error && out_code) *out_code = error_code;
      return !has_error;
    }
    for (;;) {
      cs.Enter();
      if (active_or_queued == 0) {
        bool err = has_error;
        if (err && out_err && out_err->empty())
          *out_err = error_msg;
        if (err && out_code)
          *out_code = error_code;
        cs.Leave();
        return !err;
      }
      idle_ev.Reset();
      cs.Leave();
      idle_ev.Lock();
    }
  }

  bool check_error (std::string *out_err = NULL, int *out_code = NULL)
  {
    NWindows::NSynchronization::CCriticalSectionLock lock(cs);
    if (has_error && out_err && out_err->empty())
      *out_err = error_msg;
    if (has_error && out_code)
      *out_code = error_code;
    return has_error;
  }
};

static inline uint64 EstimateMethodChainDecompMem64 (const char *method_chain)
{
  char tmp[MAX_METHOD_STRLEN];
  strncopy(tmp, (char*)method_chain, sizeof(tmp));
  CMETHOD cm[MAX_METHODS_IN_COMPRESSOR];
  int N = split(tmp, COMPRESSION_METHODS_DELIMITER, cm, MAX_METHODS_IN_COMPRESSOR);
  uint64 total = 0;
  for (int i = 0; i < N; i++)
    total += GetDecompressionMem64(cm[i]);
  return total;
}

static inline void CheckLimitDecompMem (const char *resolved, COMMAND *cmd)
{
  if (!cmd || cmd->limit_decomp_mem <= 0) return;
  char tmp_c[MAX_METHOD_STRLEN];
  strncopy(tmp_c, (char*)resolved, sizeof(tmp_c));
  CMETHOD cm_arr[MAX_METHODS_IN_COMPRESSOR];
  int N_meth = split(tmp_c, COMPRESSION_METHODS_DELIMITER, cm_arr, MAX_METHODS_IN_COMPRESSOR);
  uint64 total_req = 0;
  bool has_invalid = false;
  for (int mi = 0; mi < N_meth; mi++) {
    if (GetDecompressionMem(cm_arr[mi]) == (MemSize)FREEARC_ERRCODE_INVALID_COMPRESSOR) {
      has_invalid = true;
      continue;
    }
    uint64 mreq = GetDecompressionMem64(cm_arr[mi]);
    if (mreq > UINT64_MAX - total_req) {
      total_req = UINT64_MAX;
      break;
    }
    total_req += mreq;
  }
  if (has_invalid && total_req <= cmd->limit_decomp_mem)
    return; /* Let MultiDecompress report unsupported compression method cleanly */
#ifdef FREEARC_LIBRARY
  if (total_req > cmd->limit_decomp_mem) freearc_dll_set_errcode(FREEARC_ERRCODE_NOT_ENOUGH_MEMORY);
#endif
  CHECK(total_req <= cmd->limit_decomp_mem,
        (s, "ERROR: decompression requires %llu MB memory, exceeding -ld limit of %llu MB",
         (unsigned long long)(total_req + 1048575) / 1048576,
         (unsigned long long)(cmd->limit_decomp_mem + 1048575) / 1048576));
}

static inline std::string normalize_arc_path (const char *s)
{
  std::string out;
  if (!s) return out;
  out.reserve(strlen(s));
  for (const char *p = s; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c == '\\') c = '/';
    else if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
    out.push_back((char)c);
  }
  return out;
}

static inline bool HasUnsafeOrDupAsyncPaths (DIRECTORY_BLOCK *dirblock, COMMAND *cmd,
                                             std::unordered_set<std::string> *global_seen = NULL)
{
  if (dirblock->total_files < 0) return true;
  std::unordered_set<std::string> local_seen;
  std::unordered_set<std::string> &seen = global_seen ? *global_seen : local_seen;
  if (global_seen && seen.size() > 2000000u) return true;
  if (!global_seen) {
    size_t hint = (size_t)dirblock->total_files + 1u;
    if (hint > 65536u) hint = 65536u;
    seen.reserve(hint);
  }
  char tmpbuf[MY_FILENAME_MAX * 4];
  iterate_var(i, dirblock->total_files) {
    if (!cmd->accept_file(dirblock, i)) continue;
    if (dirblock->issymlink[i]) return true;
    if (dirblock->isdir[i]) continue;
    const char *xname = (cmd->cmd == 'e') ? dirblock->name[i]
                                          : (dirblock->copy_fullname(i, tmpbuf, sizeof(tmpbuf)) ? tmpbuf : NULL);
    if (!xname || !is_safe_archive_relpath(xname))
      return true;
    std::string norm = normalize_arc_path(xname);
    if (!seen.insert(norm).second)
      return true;
  }
  return false;
}

class PROCESS;
char *AddTempfile (char *compressor);

struct BLOCK_EXTRACTOR
{
  COMMAND *cmd;
  BASEUI  *UI;
  DirCreateCache *dir_cache;
  AsyncWriterPool *writer_pool;
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
  std::vector<uint8_t> *fpm_status_vec;
#endif
  NWindows::NSynchronization::CCriticalSection *ui_cs;
  uint64 *shared_written_bytes;
  uint64 *shared_read_bytes;
  const std::atomic<bool> *shared_abort;
  bool    threaded_ui;
  bool    use_async_writer;

  MYFILE   *infile;
  FILESIZE  bytes_left;
  DIRECTORY_BLOCK *dir;
  int       curfile;
  BOOL      included;
  int       extractUntil;
  MYFILE    local_outfile;
  MYFILE   *outfile_p;
  char      fullname[MY_FILENAME_MAX * 4];
  char      fullpath[MY_FILENAME_MAX * 4];
  char      base_dir[MY_FILENAME_MAX * 4];
  size_t    base_dir_len;
  FILESIZE  bytes_to_write;
  FILESIZE  archive_pos;
  CRC       crc;
  uint64    local_written;
  uint64    local_read;

  char     *async_buf;
  int       async_pos;
  bool      staging_async;
  bool      has_error;
  int       error_code;
  std::string error_msg;

  enum PASS { FIRST_PASS, SECOND_PASS };

  BLOCK_EXTRACTOR()
    : cmd(NULL), UI(NULL), dir_cache(NULL),
      writer_pool(NULL),
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
      fpm_status_vec(NULL),
#endif
      ui_cs(NULL), shared_written_bytes(NULL), shared_read_bytes(NULL), shared_abort(NULL),
      threaded_ui(false), use_async_writer(false),
      infile(NULL), bytes_left(0), dir(NULL), curfile(0), included(FALSE),
      extractUntil(-1), outfile_p(&local_outfile), base_dir_len(0), bytes_to_write(0),
      archive_pos(0), crc(INIT_CRC), local_written(0), local_read(0),
      async_buf(NULL), async_pos(0), staging_async(false),
      has_error(false), error_code(FREEARC_ERRCODE_GENERAL)
  {
    fullname[0] = '\0';
    fullpath[0] = '\0';
    base_dir[0] = '\0';
  }

  ~BLOCK_EXTRACTOR()
  {
    free(async_buf);
    async_buf = NULL;
  }

  void set_base_dir (const char *bdir)
  {
    if (bdir && bdir[0]) {
      size_t len = strlen(bdir);
      if (len >= sizeof(base_dir) - 2) len = sizeof(base_dir) - 2;
      memcpy(base_dir, bdir, len);
      if (!is_path_char(base_dir[len - 1]))
        base_dir[len++] = PATH_DELIMITER;
      base_dir[len] = '\0';
      base_dir_len = len;
    } else {
      base_dir[0] = '\0';
      base_dir_len = 0;
    }
    outfile_p->SetBaseDir((char*)base_dir);
  }

  bool build_fullpath (const char *xname, bool allow_empty = false)
  {
    if (!xname) return false;
    if (!xname[0]) {
      if (!allow_empty) return false;
      if (base_dir_len) memcpy(fullpath, base_dir, base_dir_len);
      fullpath[base_dir_len] = '\0';
      return true;
    }
    if (!is_safe_archive_relpath(xname))
      return false;
    size_t xlen = strlen(xname);
    if (xlen >= sizeof(fullpath) || base_dir_len >= sizeof(fullpath) - xlen)
      return false;
    if (base_dir_len) memcpy(fullpath, base_dir, base_dir_len);
    memcpy(fullpath + base_dir_len, xname, xlen + 1);
    if (!is_resolved_path_under_base(base_dir, fullpath, allow_empty))
      return false;
    return true;
  }

  void set_error (int code, const std::string &msg)
  {
    if (!has_error) {
      has_error = true;
      error_code = code;
      error_msg = msg;
    }
  }

  bool fail_open (int code, const std::string &msg)
  {
#ifdef FREEARC_LIBRARY
    if (!threaded_ui) {
      freearc_dll_set_errcode(code);
      cmd->ok = FALSE;
    }
#endif
    set_error(code, msg);
    included = FALSE;
    return false;
  }

  void flush_progress (bool is_read, bool is_write)
  {
    if (shared_abort && shared_abort->load(std::memory_order_relaxed)) {
      set_error(FREEARC_ERRCODE_OPERATION_TERMINATED, "ERROR: operation terminated by user");
      return;
    }
    if (!UI) return;
    if (threaded_ui) {
      if (ui_cs) ui_cs->Enter();
      if (is_read && local_read > 0) {
        *shared_read_bytes += local_read;
        local_read = 0;
        if (!UI->ProgressRead(*shared_read_bytes))
          set_error(FREEARC_ERRCODE_OPERATION_TERMINATED, "ERROR: operation terminated by user");
      }
      if (is_write && local_written > 0) {
        *shared_written_bytes += local_written;
        local_written = 0;
        if (!UI->ProgressWrite(*shared_written_bytes))
          set_error(FREEARC_ERRCODE_OPERATION_TERMINATED, "ERROR: operation terminated by user");
      }
      if (ui_cs) ui_cs->Leave();
    } else {
      if (is_read) {
        if (!UI->ProgressRead(archive_pos))
          set_error(FREEARC_ERRCODE_OPERATION_TERMINATED, "ERROR: operation terminated by user");
      }
      if (is_write) {
        *shared_written_bytes += local_written;
        local_written = 0;
        if (!UI->ProgressWrite(*shared_written_bytes))
          set_error(FREEARC_ERRCODE_OPERATION_TERMINATED, "ERROR: operation terminated by user");
      }
    }
  }

  bool report_progress_file (bool isdir, const char *op, FILENAME dispname, uint64 sz)
  {
    if (!UI) return true;
    if (threaded_ui && ui_cs) ui_cs->Enter();
    bool ok = UI->ProgressFile(isdir, op, dispname, sz);
    if (threaded_ui && ui_cs) ui_cs->Leave();
    return ok;
  }

  bool outfile_open (PASS pass, bool in_callback = false);
  bool outfile_write (void *buf, int size, bool in_callback = false);
  void outfile_close (bool in_callback = false);
  int  DecompressCallback (const char *what, void *buf, int size);
  void ExtractBlock (DIRECTORY_BLOCK *dirblock, int block_num, const char *pre_resolved = NULL);
};

class PROCESS
{
public:
  COMMAND *cmd;
  BASEUI  *UI;
  ARCHIVE arcinfo;
  DirCreateCache dir_cache;
  AsyncWriterPool *writer_pool;
#ifdef FREEARC_LIBRARY
  DIRECTORY_BLOCK *active_dirblock;
  BLOCK_EXTRACTOR *active_extractor;
#endif
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
  std::vector<uint8_t> fpm_status_vec;
  bool fpm_track_status;
  bool fpm_begin_dispatched;
  bool fpm_end_dispatched;
  uint64_t fpm_start_ms;
  uint64_t fpm_entries, fpm_files, fpm_dirs, fpm_skipped, fpm_orig_bytes;
#endif
  NWindows::NSynchronization::CCriticalSection ui_cs;

  DIRECTORY_BLOCK *dir;
  MYFILE outfile;
  char fullname[MY_FILENAME_MAX*4];
  uint64 writtenBytes;
  uint64 totalReadBytes;

  void ExtractFiles (DIRECTORY_BLOCK *dirblock, int block_num);
  void ExtractDirBlockParallel (DIRECTORY_BLOCK *dirblock, bool use_async_writer);

  PROCESS (COMMAND* _cmd, BASEUI* _UI, uint64 &total_files, uint64 &origsize, uint64 &compsize);
  PROCESS (COMMAND* _cmd, BASEUI* _UI, bool defer);
  PROCESS (COMMAND* _cmd, BASEUI* _UI);
  void run ();

  ~PROCESS()
  {
    delete writer_pool;
    writer_pool = NULL;
#ifdef FREEARC_LIBRARY
    delete active_extractor;
    active_extractor = NULL;
    delete active_dirblock;
    active_dirblock = NULL;
#endif
  }

  void cleanup_after_abort(int errcode);
  void quit(int errcode);
} *CurrentProcess;

static inline int extractor_callback (const char *what, void *buf, int size, void *auxdata)
{
  return ((BLOCK_EXTRACTOR*)auxdata)->DecompressCallback(what, buf, size);
}

bool BLOCK_EXTRACTOR::outfile_open (PASS pass, bool in_callback)
{
  crc = INIT_CRC;
  staging_async = false;
  bytes_to_write = dir->size[curfile];
  if (pass == SECOND_PASS && bytes_to_write == 0)
    return true;
  included = cmd->accept_file(dir, curfile);
  bool have_name = (cmd->cmd == 'e')
                       ? (dir->name[curfile] != NULL)
                       : dir->copy_fullname(curfile, fullname, sizeof(fullname));
  const char *xname = (cmd->cmd == 'e') ? dir->name[curfile] : fullname;
  if (!have_name || !build_fullpath(xname, dir->isdir[curfile] != FALSE)) {
    const char *bad = (have_name && xname) ? xname : "<oversized path>";
    return fail_open(FREEARC_ERRCODE_GENERAL, std::string("ERROR: unsafe or invalid archive path: ") + bad);
  }

  if (included && cmd->cmd != 't') {
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
    bool fpm_existed = false;
#endif
    if (cmd->to_stdout) {
      if (dir->isdir[curfile] || dir->issymlink[curfile]) {
        included = FALSE;
      }
    } else {
      if (dir->isdir[curfile]) {
        if (cmd->cmd != 'e' && fullpath[0]) {
          if (!dir_cache->ensure_parent(fullpath) ||
              path_has_symlink_component(fullpath, base_dir_len, true)) {
            return fail_open(FREEARC_ERRCODE_GENERAL, std::string("ERROR: unsafe symlink in directory path: ") + fullpath);
          }
          create_dir(fullpath);
          dir_cache->mark_created(fullpath);
#ifndef _WIN32
          if (dir->mode[curfile])
            chmod(fullpath, dir->mode[curfile] & 0777);
#endif
        }
      } else if (dir->issymlink[curfile]) {
        if (cmd->cmd != 'e') {
          if (!is_safe_symlink_target(xname, dir->symlink_target[curfile])) {
            return fail_open(FREEARC_ERRCODE_GENERAL, std::string("ERROR: unsafe symlink target for ") + xname);
          }
          if (!dir_cache->ensure_parent(fullpath) ||
              path_has_symlink_component(fullpath, base_dir_len, false)) {
            return fail_open(FREEARC_ERRCODE_GENERAL, std::string("ERROR: unsafe symlink parent path: ") + fullpath);
          }
#ifndef _WIN32
          {
            std::string base_root = (base_dir_len > 0) ? std::string(fullpath, base_dir_len) : std::string(".");
            if (!is_symlink_target_resolved_under_base(base_root.c_str(), fullpath, dir->symlink_target[curfile], true)) {
              return fail_open(FREEARC_ERRCODE_GENERAL, std::string("ERROR: unsafe chained symlink target for ") + xname);
            }
          }
#endif
#ifndef _WIN32
          if (!dir_exists(fullpath)) {
            bool sym_exists = (file_exists(fullpath) || is_link_path(fullpath));
            if (!cmd->yes && sym_exists) {
              if (cmd->no) included = FALSE;
              else {
                char answer = UI->AskOverwrite(fullpath, dir->size[curfile], dir->time[curfile]);
                switch (answer) {
                  case 'y': break;
                  case 'n': included = FALSE; break;
                  case 'a': cmd->yes = TRUE;  break;
                  case 's': cmd->no  = TRUE;  included = FALSE; break;
                  case 'q':
                    if (in_callback || threaded_ui) {
                      return fail_open(FREEARC_ERRCODE_OPERATION_TERMINATED, "ERROR: operation terminated by user");
                    }
                    CurrentProcess->quit(FREEARC_ERRCODE_OPERATION_TERMINATED);
                }
              }
            }
            if (included) {
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
              fpm_existed = sym_exists;
#endif
              dir_cache->invalidate(fullpath);
              if (unlink(fullpath) != 0 && errno != ENOENT) {
                return fail_open(FREEARC_ERRCODE_WRITE, std::string("ERROR: cannot replace path for symlink ") + fullpath + ": " + strerror(errno));
              }
              if (symlink(dir->symlink_target[curfile], fullpath) != 0) {
                return fail_open(FREEARC_ERRCODE_WRITE, std::string("ERROR: cannot create symlink ") + fullpath + ": " + strerror(errno));
              }
            }
          }
#endif
        }
      } else {
        if (path_has_symlink_component(fullpath, base_dir_len, true)) {
          return fail_open(FREEARC_ERRCODE_GENERAL, std::string("ERROR: refusing to extract through symlink: ") + fullpath);
        }
        bool target_exists = file_exists(fullpath);
        if (!cmd->yes && target_exists) {
          if (cmd->no) included = FALSE;
          else {
            char answer = UI->AskOverwrite(fullpath, dir->size[curfile], dir->time[curfile]);
            switch (answer) {
              case 'y': break;
              case 'n': included = FALSE; break;
              case 'a': cmd->yes = TRUE;  break;
              case 's': cmd->no  = TRUE;  included = FALSE; break;
              case 'q':
                if (in_callback || threaded_ui) {
                  return fail_open(FREEARC_ERRCODE_OPERATION_TERMINATED, "ERROR: operation terminated by user");
                }
                CurrentProcess->quit(FREEARC_ERRCODE_OPERATION_TERMINATED);
            }
          }
        }
        if (included) {
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
          fpm_existed = target_exists;
#endif
          if (use_async_writer && writer_pool && writer_pool->is_started() && bytes_to_write <= AsyncWriterPool::MAX_ASYNC_FILE_SIZE) {
            if (bytes_to_write == 0) {
              staging_async = true;
              async_pos = 0;
            } else {
              async_buf = (char*)malloc((size_t)bytes_to_write);
              if (async_buf) {
                staging_async = true;
                async_pos = 0;
              }
            }
          }
          if (!staging_async) {
            outfile_p->setname(xname);
            if (!dir_cache->ensure_parent(outfile_p->filename) ||
                path_has_symlink_component(outfile_p->filename, base_dir_len, true) ||
                !outfile_p->tryOpenWriteDirect(true)) {
              return fail_open(FREEARC_ERRCODE_WRITE, std::string("ERROR: can't open file ") + outfile_p->filename);
            }
          }
        }
      }
    }
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
    if (fpm_status_vec && curfile >= 0 && (size_t)curfile < fpm_status_vec->size()) {
      (*fpm_status_vec)[(size_t)curfile] = fpm_existed ? (uint8_t)FPM_STATUS_OVERWRITTEN
                                                       : (uint8_t)FPM_STATUS_EXTRACTED;
    }
#endif
  }
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
  if (!included && fpm_status_vec && curfile >= 0 && (size_t)curfile < fpm_status_vec->size()) {
    (*fpm_status_vec)[(size_t)curfile] = (uint8_t)FPM_STATUS_SKIPPED;
  }
#endif

  if (pass == FIRST_PASS || dir->size[curfile] > 0)
    if (!(dir->isdir[curfile] && cmd->cmd != 'x'))
      if (!report_progress_file(dir->isdir[curfile], included ? (cmd->cmd == 't' ? "Testing" : "Extracting") : "Skipping", (FILENAME)xname, bytes_to_write)) {
        if (in_callback || threaded_ui) {
#ifdef FREEARC_LIBRARY
          if (!threaded_ui) cmd->ok = FALSE;
#endif
          set_error(FREEARC_ERRCODE_OPERATION_TERMINATED, "ERROR: operation terminated by user");
          return false;
        }
        CurrentProcess->quit(FREEARC_ERRCODE_OPERATION_TERMINATED);
      }
  return true;
}

bool BLOCK_EXTRACTOR::outfile_write (void *buf, int size, bool in_callback)
{
  if (!staging_async)
    crc = UpdateCRC(buf, size, crc);
  if (included && cmd->cmd != 't' && size) {
    if (cmd->to_stdout) {
      size_t written = fwrite(buf, 1, size, stdout);
      if (written != (size_t)size) {
#ifdef FREEARC_LIBRARY
        if (in_callback && !threaded_ui) { freearc_dll_set_errcode(FREEARC_ERRCODE_WRITE); return false; }
#endif
        set_error(FREEARC_ERRCODE_WRITE, "ERROR: file write failed (stdout)");
        if (in_callback || threaded_ui) return false;
        CurrentProcess->quit(FREEARC_ERRCODE_WRITE);
      }
    } else if (staging_async) {
      memcpy(async_buf + async_pos, buf, (size_t)size);
      async_pos += size;
    } else {
      outfile_p->write(buf, size);
    }
  }
  local_written += (uint64)size;
  if (!threaded_ui || local_written >= 262144) {
    flush_progress(false, true);
    if (has_error) {
#ifdef FREEARC_LIBRARY
      if (in_callback && !threaded_ui) { cmd->ok = FALSE; return false; }
#endif
      if (in_callback || threaded_ui) return false;
      CurrentProcess->quit(error_code);
    }
  }
  return true;
}

void BLOCK_EXTRACTOR::outfile_close (bool in_callback)
{
  (void)in_callback;
  if (included) {
    if (!staging_async && (crc ^ INIT_CRC) != dir->crc[curfile]) {
      free(async_buf);
      async_buf = NULL;
      staging_async = false;
      if (!cmd->to_stdout && cmd->cmd != 't' && !dir->isdir[curfile] && !dir->issymlink[curfile]) {
        if (outfile_p->isopen()) { outfile_p->close(); outfile_p->remove(); }
      }
      if (threaded_ui) {
#ifdef FREEARC_LIBRARY
        freearc_dll_set_errcode(FREEARC_ERRCODE_BAD_COMPRESSED_DATA);
#endif
        set_error(FREEARC_ERRCODE_BAD_COMPRESSED_DATA, std::string("ERROR: file ") + fullpath + " failed CRC check");
        included = FALSE;
        return;
      }
#ifdef FREEARC_LIBRARY
      freearc_dll_set_errcode(FREEARC_ERRCODE_BAD_COMPRESSED_DATA);
      CHECK(false, (s, "ERROR: file %.4096s failed CRC check", fullpath));
#endif
      CHECK(false, (s, "ERROR: file %.4096s failed CRC check", fullpath));
    }

    if (cmd->to_stdout) {
      fflush(stdout);
    } else if (cmd->cmd != 't' && !dir->isdir[curfile] && !dir->issymlink[curfile]) {
      bool apply_mode = false;
      unsigned int mode = 0;
#ifndef _WIN32
      if (dir->mode[curfile]) {
        apply_mode = true;
        mode = dir->mode[curfile];
      }
#endif
      if (staging_async && writer_pool) {
        char *buf_to_send = async_buf;
        async_buf = NULL;
        staging_async = false;
        if (!writer_pool->enqueue(fullpath, buf_to_send, async_pos, dir->time[curfile], mode, apply_mode,
                                  true, dir->crc[curfile])) {
          std::string werr;
          int wcode = FREEARC_ERRCODE_WRITE;
          writer_pool->check_error(&werr, &wcode);
#ifdef FREEARC_LIBRARY
          if (!threaded_ui) { freearc_dll_set_errcode(wcode); cmd->ok = FALSE; }
#endif
          set_error(wcode, werr.empty() ? std::string("ERROR: async file write failed") : werr);
        }
      } else {
        outfile_p->closeWithMeta(dir->time[curfile], mode, apply_mode);
      }
    }
  }
  included = FALSE;
}

int BLOCK_EXTRACTOR::DecompressCallback (const char *what, void *buf, int size)
{
  if (strequ(what, "read")) {
    if (has_error || bytes_left <= 0 || size <= 0) return 0;
    int read_bytes = (int)mymin((uint64)bytes_left, (uint64)size);
    if (read_bytes <= 0) return 0;
    if (!threaded_ui || local_read >= 262144) {
      flush_progress(true, false);
      if (has_error || (shared_abort && shared_abort->load(std::memory_order_relaxed))) {
        if (threaded_ui) return FREEARC_ERRCODE_OPERATION_TERMINATED;
#ifdef FREEARC_LIBRARY
        cmd->ok = FALSE;
        return FREEARC_ERRCODE_OPERATION_TERMINATED;
#else
        CurrentProcess->quit(error_code);
#endif
      }
    }
    int len = infile->tryRead(buf, read_bytes);
    if (len > 0) {
      bytes_left -= len;
      archive_pos += len;
      local_read += (uint64)len;
    }
    return len;

  } else if (strequ(what, "write")) {
    if (has_error) return FREEARC_ERRCODE_OPERATION_TERMINATED;
    int origsize = size;
    if (curfile > extractUntil) return FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED;
    while (size > 0) {
      int n = (int)mymin(bytes_to_write, (FILESIZE)size);
      if (!outfile_write(buf, n, true)) return FREEARC_ERRCODE_OPERATION_TERMINATED;
      bytes_to_write -= n;
      if (bytes_to_write == 0) {
        outfile_close(true);
        if (has_error) return FREEARC_ERRCODE_OPERATION_TERMINATED;
        if (++curfile > extractUntil) return FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED;
        if (!outfile_open(SECOND_PASS, true)) return FREEARC_ERRCODE_OPERATION_TERMINATED;
      }
      buf = (uint8*)buf + n;
      size -= n;
    }
    return origsize;

  } else return FREEARC_ERRCODE_NOT_IMPLEMENTED;
}

// Add "tempfile" to compressors chain if required
char *AddTempfile (char *compressor)
{
  char *c = (compressor = strdup_msg(compressor));
  int  compressor_len = strlen(compressor);
  char *buffering = "tempfile";
  char PLUS[] = {COMPRESSION_METHODS_DELIMITER, '\0'};

  CMETHOD  cm[MAX_METHODS_IN_COMPRESSOR];
  uint64 memi[MAX_METHODS_IN_COMPRESSOR];
  int N = split(compressor, COMPRESSION_METHODS_DELIMITER, cm, MAX_METHODS_IN_COMPRESSOR);
  uint64 mem = 0;
  for (int i = 0; i < N; i++)
    mem += memi[i] = GetDecompressionMem(cm[i]);

  uint64 phys = GetPhysicalMemory();
  uint64 maxmem = phys > 0 ? (phys / 4 * 3) : (4ULL * gb);
  uint64 maxalloc = GetMaxMemToAlloc();
  if (maxalloc > 0)
    maxmem = mymin(maxmem, maxalloc);
  if (CurrentProcess && CurrentProcess->cmd && CurrentProcess->cmd->limit_decomp_mem > 0)
    maxmem = mymin(maxmem, CurrentProcess->cmd->limit_decomp_mem);
  else
  {
    // On 64-bit systems with no explicit -ld limit, do not inject tempfile buffering
    free(compressor);
    return NULL;
  }

  if (mem > maxmem)
  {
    compressor = (char*) malloc_msg(compressor_len + (strlen(buffering) + strlen(PLUS)) * (N - 1) + 1);

    strcpy(compressor, cm[0]);
    mem = memi[0];

    for (int i = 1; i < N; i++)
    {
      if (mem > 0 && mem + memi[i] > maxmem)
      {
        strcat(compressor, PLUS);
        strcat(compressor, buffering);
        mem = 0;
      }
      strcat(compressor, PLUS);
      strcat(compressor, cm[i]);
      mem += memi[i];
    }
    free(c);
    return compressor;
  }

  free(c);
  return NULL;
}

void BLOCK_EXTRACTOR::ExtractBlock (DIRECTORY_BLOCK *dirblock, int block_num, const char *pre_resolved)
{
  dir = dirblock;
  BLOCK& data_block(dirblock->data_block[block_num]);
  extractUntil = -1;
  for (curfile = dirblock->block_start(block_num); curfile < dirblock->block_end(block_num); curfile++) {
    if (cmd->accept_file(dirblock, curfile)) {
      if (dir->size[curfile] == 0) {
        if (!cmd->to_stdout) {
          if (!outfile_open(FIRST_PASS)) return;
          outfile_close(false);
          if (has_error) return;
        }
      } else {
        extractUntil = curfile;
      }
    }
  }
  if (extractUntil >= 0) {
    infile->seek(archive_pos = data_block.pos);
    bytes_left = data_block.compsize;
    curfile = dirblock->block_start(block_num);
    if (!outfile_open(SECOND_PASS)) return;

    char resolved[MAX_METHOD_STRLEN];
    if (pre_resolved) {
      strncopy(resolved, (char*)pre_resolved, sizeof(resolved));
    } else {
#if defined(FREEARC_LIBRARY) || defined(FREEARC_GUI)
      int prc = ResolveArchiveBlockPassword(data_block.compressor, resolved);
#ifdef FREEARC_LIBRARY
      if (prc < 0) {
        freearc_dll_set_errcode(prc == FREEARC_ERRCODE_BAD_COMPRESSED_DATA ? FREEARC_ERRCODE_BAD_COMPRESSED_DATA :
                                prc == FREEARC_ERRCODE_OPERATION_TERMINATED ? FREEARC_ERRCODE_OPERATION_TERMINATED :
                                prc == FREEARC_ERRCODE_NOT_ENOUGH_MEMORY ? FREEARC_ERRCODE_NOT_ENOUGH_MEMORY :
                                prc == FREEARC_ERRCODE_GENERAL ? FREEARC_ERRCODE_GENERAL :
                                FREEARC_ERRCODE_INVALID_COMPRESSOR);
      }
#endif
      CHECK(prc != FREEARC_ERRCODE_OPERATION_TERMINATED, (s, "ERROR: operation terminated by user"));
#else
      size_t plen = 0;
      const char *pbytes = GetArchivePasswordBytes(&plen);
      int prc = ApplyPasswordBytesToCompressor(data_block.compressor, pbytes, plen, resolved);
#endif
      CHECK(prc != FREEARC_ERRCODE_GENERAL, (s, "ERROR: archive is encrypted, use -pPassword"));
      CHECK(prc != FREEARC_ERRCODE_BAD_COMPRESSED_DATA, (s, "ERROR: wrong password"));
      CHECK(prc != FREEARC_ERRCODE_NOT_ENOUGH_MEMORY, (s, "ERROR: KDF decompression memory exceeds -ld limit or out of memory"));
      CHECK(prc >= 0, (s, "ERROR: unsupported compression method %s", data_block.compressor));
      CheckLimitDecompMem(resolved, cmd);
    }

    char *compressor = AddTempfile(resolved);
    int result = MultiDecompress(compressor ? compressor : resolved, extractor_callback, this);
    char safe_method[MAX_METHOD_STRLEN];
    HideEncryptionKeys(resolved, safe_method);
    {
      volatile char *vp = resolved;
      for (size_t zi = 0; zi < sizeof(resolved); zi++) vp[zi] = 0;
    }
    if (compressor) {
      volatile char *vp = compressor;
      while (*vp) *vp++ = 0;
      free(compressor);
      compressor = NULL;
    }
    if (has_error) {
      if (outfile_p->isopen()) { outfile_p->close(); outfile_p->remove(); }
      flush_progress(true, true);
      return;
    }
#ifdef FREEARC_LIBRARY
    if (result < 0 && result != FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED) {
      freearc_dll_set_errcode(result);
    }
    if (!threaded_ui) {
      if (result < 0 && result != FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED) {
        if (outfile_p->isopen()) { outfile_p->close(); outfile_p->remove(); }
      }
      CHECK(result != FREEARC_ERRCODE_OPERATION_TERMINATED, (s, "ERROR: operation terminated by user"));
    } else if (result == FREEARC_ERRCODE_OPERATION_TERMINATED) {
      if (outfile_p->isopen()) { outfile_p->close(); outfile_p->remove(); }
      set_error(result, "ERROR: operation terminated by user");
      return;
    }
#endif
    if (result == FREEARC_ERRCODE_INVALID_COMPRESSOR) {
      std::string rcopy(safe_method);
      if (threaded_ui) {
        set_error(result, std::string("ERROR: unsupported compression method ") + rcopy);
        return;
      }
      CHECK(false, (s, "ERROR: unsupported compression method %s", rcopy.c_str()));
    }
    if (result < 0 && result != FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED) {
      if (outfile_p->isopen()) { outfile_p->close(); outfile_p->remove(); }
      if (threaded_ui) {
        set_error(result, "ERROR: archive data corrupted (decompression fails)");
        return;
      }
      CHECK(false, (s, "ERROR: archive data corrupted (decompression fails)"));
    }
    outfile_close(false);
  }
  flush_progress(true, true);
}

void PROCESS::ExtractFiles (DIRECTORY_BLOCK *dirblock, int block_num)
{
  dir = dirblock;
#ifdef FREEARC_LIBRARY
  delete active_extractor;
  active_extractor = new BLOCK_EXTRACTOR();
  BLOCK_EXTRACTOR &ex = *active_extractor;
#else
  BLOCK_EXTRACTOR ex;
#endif
  ex.cmd = cmd;
  ex.UI  = UI;
  ex.dir_cache = &dir_cache;
  ex.writer_pool = writer_pool;
  ex.use_async_writer = (writer_pool != NULL);
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
  if (fpm_track_status) ex.fpm_status_vec = &fpm_status_vec;
#endif
  ex.ui_cs = &ui_cs;
  ex.shared_written_bytes = &writtenBytes;
  ex.shared_read_bytes    = &totalReadBytes;
  ex.threaded_ui = false;
  ex.infile = &dirblock->arcfile;
  ex.outfile_p = &outfile;
  if (cmd->cmd != 't' && !cmd->to_stdout)
    ex.set_base_dir(UI->GetOutDir());
  ex.ExtractBlock(dirblock, block_num);
  if (ex.has_error) {
#ifdef FREEARC_LIBRARY
    freearc_dll_set_errcode(ex.error_code);
    cmd->ok = FALSE;
    char emsg[4096];
    strncopy(emsg, (char*)ex.error_msg.c_str(), sizeof(emsg));
    delete active_extractor;
    active_extractor = NULL;
    CHECK(false, (s, "%s", emsg));
#else
    CHECK(false, (s, "%.4096s", ex.error_msg.c_str()));
#endif
  }
#ifdef FREEARC_LIBRARY
  delete active_extractor;
  active_extractor = NULL;
#endif
}

struct ParallelBlockTask {
  int         block_num;
  uint64      decomp_mem;
  uint64      mem_fixed;
  uint64      mem_per_worker;
  uint64      priority;
  int         max_w;
  int         floor_w;
  int         assigned_w;
  std::string resolved;
  bool        done;
  bool        started;

  uint64 mem_for_w (int w) const {
    return (mem_per_worker == 0) ? decomp_mem : (mem_fixed + (uint64)w * mem_per_worker);
  }
};

static inline int codec_cost_factor (const char *resolved)
{
  if (!resolved) return 1;
  if (strstr(resolved, "ppmd")  != NULL) return 16;
  if (strstr(resolved, "grzip") != NULL) return 8;
  if (strstr(resolved, "tta")   != NULL) return 4;
  if (strstr(resolved, "lzma")  != NULL) return 2;
  return 1;
}

static inline void compute_task_profile (ParallelBlockTask &task, const char *resolved,
                                         uint64 origsize, uint64 compsize,
                                         int max_threads, uint64 ram_budget)
{
  decompress_block_threads = 1;
  uint64 m1 = EstimateMethodChainDecompMem64(resolved);
  decompress_block_threads = 2;
  uint64 m2 = EstimateMethodChainDecompMem64(resolved);
  decompress_block_threads = 0;

  task.mem_per_worker = (m2 > m1) ? (m2 - m1) : 0ULL;
  task.mem_fixed      = (m1 > task.mem_per_worker) ? (m1 - task.mem_per_worker) : m1;

  char tmp[MAX_METHOD_STRLEN];
  strncopy(tmp, (char*)resolved, sizeof(tmp));
  CMETHOD cm[MAX_METHODS_IN_COMPRESSOR];
  int N = split(tmp, COMPRESSION_METHODS_DELIMITER, cm, MAX_METHODS_IN_COMPRESSOR);

  bool has_4x4 = false;
  int max_4x4 = 1;
  int max_grz = 1;
  for (int i = 0; i < N; i++) {
    bool is_4x4 = (strncmp(cm[i], "4x4", 3) == 0 && (cm[i][3] == ':' || cm[i][3] == '\0'));
    bool is_grz = (strncmp(cm[i], "grzip", 5) == 0 && (cm[i][5] == ':' || cm[i][5] == '\0'));
    if (!is_4x4 && !is_grz) continue;

    COMPRESSION_METHOD *pm = ParseCompressionMethod(cm[i]);
    if (!pm) continue;
    int bs_i = pm->doit((char*)"get_block_size", 0, NULL, NULL);
    int nt_i = is_4x4 ? pm->doit((char*)"get_threads", 0, NULL, NULL) : 0;
    delete pm;

    uint64 bs = (bs_i > 0) ? (uint64)bs_i : (8ULL * mb);
    uint64 chunks = (origsize <= bs) ? 1ULL : ((origsize + bs - 1ULL - bs / 4ULL) / bs);
    int w = mymin(max_threads, (int)mymax(1ULL, chunks));
    if (is_4x4) {
      has_4x4 = true;
      if (nt_i != 1 && w > max_4x4) max_4x4 = w;
    } else if (is_grz) {
      if (w > max_grz) max_grz = w;
    }
  }

  task.max_w = mymax(1, has_4x4 ? max_4x4 : max_grz);
  int ram_cap_w = 1;
  for (int w = task.max_w; w >= 1; w--) {
    if (task.mem_for_w(w) <= ram_budget) {
      ram_cap_w = w;
      break;
    }
  }
  if (task.max_w >= 4) {
    int want_floor = (max_threads >= 4) ? mymax(2, max_threads / 4) : 1;
    task.floor_w = mymin(task.max_w, mymin(ram_cap_w, want_floor));
  } else {
    task.floor_w = 1;
  }
  task.assigned_w = 1;
  uint64 tot = origsize + compsize;
  task.priority = (tot > 0ULL ? tot : 1ULL) * (uint64)codec_cost_factor(resolved);
}

struct ParallelExecState {
  PROCESS          *proc;
  DIRECTORY_BLOCK  *dirblock;
  std::vector<ParallelBlockTask> tasks;
  NWindows::NSynchronization::CCriticalSection sched_cs;
  NWindows::NSynchronization::CManualResetEvent sched_ev;
  uint64 active_mem;
  int    active_weight;
  int    active_blocks;
  int    remaining_tasks;
  int    max_threads;
  uint64 ram_budget;
  bool   use_async_writer;
  std::atomic<bool> abort_flag;
  bool   has_error;
  int    error_code;
  std::string error_msg;
  std::string base_dir;

  ParallelExecState()
    : proc(NULL), dirblock(NULL), sched_ev(false),
      active_mem(0), active_weight(0), active_blocks(0), remaining_tasks(0),
      max_threads(1), ram_budget(0), use_async_writer(false),
      abort_flag(false), has_error(false), error_code(FREEARC_ERRCODE_GENERAL) {}
};

static bool open_worker_infile_guarded (MYFILE *f, FILENAME name)
{
  if (setjmp(jumper) != 0) {
    jmpready = FALSE;
    return false;
  }
  jmpready = TRUE;
  f->open(name, READ_MODE);
  jmpready = FALSE;
  return true;
}

extern "C" void UnwindClsThreadState(void);

static void extract_block_guarded (BLOCK_EXTRACTOR *ex, DIRECTORY_BLOCK *dirblock, int block_num, const char *resolved, int picked_w)
{
  if (setjmp(jumper) != 0) {
    jmpready = FALSE;
    UnwindClsThreadState();
    decompress_block_threads = 0;
    if (ex->outfile_p->isopen()) { ex->outfile_p->close(); ex->outfile_p->remove(); }
    if (!ex->has_error) {
#ifdef FREEARC_LIBRARY
      const char *msg = unarc_last_error();
      ex->set_error(FREEARC_ERRCODE_GENERAL, (msg && msg[0]) ? std::string(msg) : std::string("ERROR: decompression failed"));
#else
      ex->set_error(FREEARC_ERRCODE_GENERAL, std::string("ERROR: decompression failed"));
#endif
    }
    return;
  }
  jmpready = TRUE;
  decompress_block_threads = picked_w;
  ex->ExtractBlock(dirblock, block_num, resolved);
  decompress_block_threads = 0;
  jmpready = FALSE;
}

static DWORD WINAPI parallel_block_worker (void *arg)
{
  ParallelExecState *st = (ParallelExecState*)arg;
  MYFILE local_infile;
  if (!open_worker_infile_guarded(&local_infile, st->proc->cmd->arcname)) {
    st->sched_cs.Enter();
    if (!st->has_error) {
      st->has_error = true;
      st->error_code = FREEARC_ERRCODE_READ;
      st->error_msg = std::string("ERROR: can't open file ") + MYFILE(st->proc->cmd->arcname).displayname();
    }
    st->abort_flag.store(true, std::memory_order_relaxed);
    st->sched_ev.Set();
    st->sched_cs.Leave();
    return 0;
  }

  for (;;) {
    int picked = -1;
    st->sched_cs.Enter();
    if (st->abort_flag.load(std::memory_order_relaxed) || st->remaining_tasks == 0) {
      st->sched_ev.Set();
      st->sched_cs.Leave();
      break;
    }

    int picked_w = 1;
    uint64 best_pri = 0;
    int avail_threads = (st->active_blocks == 0) ? st->max_threads : (st->max_threads - st->active_weight);
    for (size_t i = 0; i < st->tasks.size(); i++) {
      ParallelBlockTask &t = st->tasks[i];
      if (t.started || t.done) continue;
      if (st->active_blocks > 0 && avail_threads <= 0) break;

      int cap_w = mymin(t.max_w, mymax(1, avail_threads));
      int cand_w = 0;
      if (st->active_blocks == 0) {
        cand_w = 1;
        for (int w = cap_w; w >= 1; w--) {
          if (t.mem_for_w(w) <= st->ram_budget) {
            cand_w = w;
            break;
          }
        }
      } else {
        uint64 rem_mem = (st->ram_budget > st->active_mem) ? (st->ram_budget - st->active_mem) : 0ULL;
        for (int w = cap_w; w >= t.floor_w; w--) {
          if (t.mem_for_w(w) <= rem_mem) {
            cand_w = w;
            break;
          }
        }
      }

      if (cand_w >= 1) {
        if (picked < 0 || t.priority > best_pri) {
          picked = (int)i;
          picked_w = cand_w;
          best_pri = t.priority;
        }
      }
    }

    if (picked >= 0) {
      ParallelBlockTask &t = st->tasks[picked];
      if (t.max_w > 1 && picked_w > t.floor_w) {
        int reserve = 0;
        for (size_t j = 0; j < st->tasks.size(); j++) {
          if ((int)j == picked) continue;
          const ParallelBlockTask &u = st->tasks[j];
          if (u.started || u.done) continue;
          if (u.priority * 3ULL >= t.priority) {
            int want = mymin(u.max_w, mymax(u.floor_w, avail_threads / 2));
            if (want > reserve) reserve = want;
          }
        }
        if (reserve > 0 && avail_threads - reserve >= t.floor_w)
          picked_w = mymin(picked_w, avail_threads - reserve);
      }
      t.started    = true;
      t.assigned_w = picked_w;
      st->active_mem    += t.mem_for_w(picked_w);
      st->active_weight += picked_w;
      st->active_blocks++;
      st->sched_cs.Leave();
    } else {
      st->sched_ev.Reset();
      st->sched_cs.Leave();
      st->sched_ev.Lock();
      continue;
    }

    ParallelBlockTask &t = st->tasks[picked];
    BLOCK_EXTRACTOR ex;
    ex.cmd = st->proc->cmd;
    ex.UI  = st->proc->UI;
    ex.dir_cache = &st->proc->dir_cache;
    ex.writer_pool = st->proc->writer_pool;
    ex.use_async_writer = st->use_async_writer;
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
    if (st->proc->fpm_track_status) ex.fpm_status_vec = &st->proc->fpm_status_vec;
#endif
    ex.ui_cs = &st->proc->ui_cs;
    ex.shared_written_bytes = &st->proc->writtenBytes;
    ex.shared_read_bytes    = &st->proc->totalReadBytes;
    ex.shared_abort         = &st->abort_flag;
    ex.threaded_ui = true;
    ex.infile = &local_infile;
    if (!st->base_dir.empty())
      ex.set_base_dir(st->base_dir.c_str());

    extract_block_guarded(&ex, st->dirblock, t.block_num, t.resolved.c_str(), picked_w);
    if (!t.resolved.empty()) {
      volatile char *vp = (volatile char *)&t.resolved[0];
      for (size_t k = 0; k < t.resolved.size(); k++) vp[k] = 0;
      t.resolved.clear();
    }

    st->sched_cs.Enter();
    t.done = true;
    st->active_mem    -= t.mem_for_w(t.assigned_w);
    st->active_weight -= t.assigned_w;
    st->active_blocks--;
    st->remaining_tasks--;
    if (ex.has_error) {
      if (!st->has_error) {
        st->has_error = true;
        st->error_code = ex.error_code;
        st->error_msg = ex.error_msg;
      }
      st->abort_flag.store(true, std::memory_order_relaxed);
    }
    st->sched_ev.Set();
    st->sched_cs.Leave();
  }

  ppmd_release_thread_arenas();
  return 0;
}

void PROCESS::ExtractDirBlockParallel (DIRECTORY_BLOCK *dirblock, bool use_async_writer)
{
  dir = dirblock;
  ParallelExecState st;
  st.proc = this;
  st.dirblock = dirblock;
  st.max_threads = mymax(1, GetCompressionThreads());
  st.use_async_writer = use_async_writer;
  if (cmd->cmd != 't' && !cmd->to_stdout)
    st.base_dir = UI->GetOutDir();

  uint64 phys  = GetPhysicalMemory();
  uint64 avail = GetAvailablePhysicalMemory();
  uint64 base  = (avail > 0 && phys > 0) ? mymax(avail, phys / 2) : (phys > 0 ? phys : (uint64)4 * gb);
  st.ram_budget = (base / 4) * 3;
  if (cmd->limit_decomp_mem > 0)
    st.ram_budget = mymin(st.ram_budget, cmd->limit_decomp_mem);

  int non_empty_blocks = 0;
  st.tasks.reserve(dirblock->data_block.size);
  iterate_array(b, dirblock->data_block) {
    bool any_accepted = false;
    bool has_non_empty = false;
    uint64 block_orig = 0;
    for (int f = dirblock->block_start(b); f < dirblock->block_end(b); f++) {
      block_orig += (uint64)dirblock->size[f];
      if (cmd->accept_file(dirblock, f)) {
        any_accepted = true;
        if (dirblock->size[f] > 0)
          has_non_empty = true;
      }
    }
    if (!any_accepted) continue;

    ParallelBlockTask task;
    task.block_num = b;
    task.done = false;
    task.started = false;
    if (has_non_empty) {
      char resolved[MAX_METHOD_STRLEN];
      resolved[0] = 0;
      struct ResolvedWiper {
        char *p;
        size_t n;
        ~ResolvedWiper() {
          volatile char *vp = (volatile char *)p;
          for (size_t k = 0; k < n; k++) vp[k] = 0;
        }
      } _resolved_wiper = {resolved, sizeof(resolved)};
#if defined(FREEARC_LIBRARY) || defined(FREEARC_GUI)
      int prc = ResolveArchiveBlockPassword(dirblock->data_block[b].compressor, resolved);
#ifdef FREEARC_LIBRARY
      if (prc < 0) {
        freearc_dll_set_errcode(prc == FREEARC_ERRCODE_BAD_COMPRESSED_DATA ? FREEARC_ERRCODE_BAD_COMPRESSED_DATA :
                                prc == FREEARC_ERRCODE_OPERATION_TERMINATED ? FREEARC_ERRCODE_OPERATION_TERMINATED :
                                prc == FREEARC_ERRCODE_NOT_ENOUGH_MEMORY ? FREEARC_ERRCODE_NOT_ENOUGH_MEMORY :
                                prc == FREEARC_ERRCODE_GENERAL ? FREEARC_ERRCODE_GENERAL :
                                FREEARC_ERRCODE_INVALID_COMPRESSOR);
      }
#endif
      CHECK(prc != FREEARC_ERRCODE_OPERATION_TERMINATED, (s, "ERROR: operation terminated by user"));
#else
      size_t plen = 0;
      const char *pbytes = GetArchivePasswordBytes(&plen);
      int prc = ApplyPasswordBytesToCompressor(dirblock->data_block[b].compressor, pbytes, plen, resolved);
#endif
      CHECK(prc != FREEARC_ERRCODE_GENERAL, (s, "ERROR: archive is encrypted, use -pPassword"));
      CHECK(prc != FREEARC_ERRCODE_BAD_COMPRESSED_DATA, (s, "ERROR: wrong password"));
      CHECK(prc != FREEARC_ERRCODE_NOT_ENOUGH_MEMORY, (s, "ERROR: KDF decompression memory exceeds -ld limit or out of memory"));
      CHECK(prc >= 0, (s, "ERROR: unsupported compression method %s", dirblock->data_block[b].compressor));
      CheckLimitDecompMem(resolved, cmd);
      task.resolved = resolved;
      task.decomp_mem = EstimateMethodChainDecompMem64(resolved);
      compute_task_profile(task, resolved,
                           block_orig,
                           (uint64)dirblock->data_block[b].compsize,
                           st.max_threads, st.ram_budget);
      non_empty_blocks++;
    } else {
      task.decomp_mem = 0;
      task.mem_fixed = 0;
      task.mem_per_worker = 0;
      task.max_w = 1;
      task.floor_w = 1;
      task.assigned_w = 1;
      task.priority = 1;
    }
    st.tasks.push_back(task);
  }

  if (st.tasks.empty()) return;
  if (st.tasks.size() == 1 || non_empty_blocks <= 1) {
    iterate_array(b, dirblock->data_block)
      ExtractFiles(dirblock, b);
    return;
  }

  // Guarantee lazy CRC table and PCLMUL CPU feature detection are initialized on main thread
  UpdateCRC((void*)"", 1, INIT_CRC);

  st.remaining_tasks = (int)st.tasks.size();
  int num_workers = mymin(st.max_threads, (int)st.tasks.size());
  std::vector<NWindows::CThread> workers((size_t)num_workers);
  int created = 0;
  for (int i = 0; i < num_workers; i++) {
    if (workers[i].Create(parallel_block_worker, &st))
      created++;
    else
      workers[i].Close();
  }
  if (created == 0) {
    // Fall back to serial extraction when no worker thread could be spawned.
    iterate_array(b, dirblock->data_block)
      ExtractFiles(dirblock, b);
    return;
  }
  for (int i = 0; i < num_workers; i++) {
    workers[i].Wait();
    workers[i].Close();
  }

  if (writer_pool) {
    std::string werr;
    int wcode = FREEARC_ERRCODE_WRITE;
    if (!writer_pool->wait_empty(&werr, &wcode) && !st.has_error) {
      st.has_error = true;
      st.error_code = wcode;
      st.error_msg = werr;
    }
  }
  if (!st.has_error && st.remaining_tasks > 0) {
    st.has_error = true;
    st.error_code = FREEARC_ERRCODE_GENERAL;
    st.error_msg = "ERROR: parallel extraction ended with unfinished tasks";
  }
  if (st.has_error) {
#ifdef FREEARC_LIBRARY
    freearc_dll_set_errcode(st.error_code);
    cmd->ok = FALSE;
#endif
    CHECK(false, (s, "%s", st.error_msg.c_str()));
  }
}

PROCESS::PROCESS (COMMAND* _cmd, BASEUI* _UI, uint64 &total_files, uint64 &origsize, uint64 &compsize)
  : cmd(_cmd), UI(_UI),
    writer_pool(NULL),
#ifdef FREEARC_LIBRARY
    active_dirblock(NULL), active_extractor(NULL),
#endif
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
    fpm_track_status(false), fpm_begin_dispatched(false), fpm_end_dispatched(false),
    fpm_start_ms(0), fpm_entries(0), fpm_files(0), fpm_dirs(0), fpm_skipped(0), fpm_orig_bytes(0),
#endif
    dir(NULL), writtenBytes(0), totalReadBytes(0)
{
  CurrentProcess = this;
  SetCompressionThreads (_cmd->custom_threads > 0 ? _cmd->custom_threads : GetProcessorsCount());
#ifndef FREEARC_SFX
  SetCRCPoly (_cmd->crc_poly);
#endif

  arcinfo.arcfile.open (cmd->arcname, READ_MODE);
  arcinfo.read_structure();
#ifdef FREEARC_SFX
  if (!cmd->list_cmd()) {
    bool first_is_hdr = (arcinfo.control_blocks_descriptors.size > 0 &&
                         arcinfo.control_blocks_descriptors[0].type == HEADER_BLOCK);
    std::string embed_err;
    CHECK(sfx_embed_cls_prepare(arcinfo.arcfile, arcinfo.SFXSize, embed_err, first_is_hdr),
          (s, "%s", embed_err.c_str()));
  }
#endif
  total_files = origsize = compsize = 0;

  iterate_array (i, arcinfo.control_blocks_descriptors) {
    BLOCK& block_descriptor = arcinfo.control_blocks_descriptors[i];
    if (block_descriptor.type == DIR_BLOCK) {
#ifdef FREEARC_LIBRARY
      delete active_dirblock;
      active_dirblock = new DIRECTORY_BLOCK (arcinfo);
      active_dirblock->read (block_descriptor);
      DIRECTORY_BLOCK &dirblock = *active_dirblock;
#else
      DIRECTORY_BLOCK dirblock (arcinfo, block_descriptor);
#endif
      iterate_var (i, dirblock.total_files)
      	origsize += dirblock.size[i];
      iterate_array (i, dirblock.data_block)
      	compsize += dirblock.data_block[i].compsize;
      total_files += dirblock.total_files;
    }
  }
}

PROCESS::PROCESS (COMMAND* _cmd, BASEUI* _UI, bool defer)
  : cmd(_cmd), UI(_UI),
    writer_pool(NULL),
#ifdef FREEARC_LIBRARY
    active_dirblock(NULL), active_extractor(NULL),
#endif
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
    fpm_track_status(false), fpm_begin_dispatched(false), fpm_end_dispatched(false),
    fpm_start_ms(0), fpm_entries(0), fpm_files(0), fpm_dirs(0), fpm_skipped(0), fpm_orig_bytes(0),
#endif
    dir(NULL), writtenBytes(0), totalReadBytes(0)
{
  CurrentProcess = this;
  if (!defer)
    run();
}

PROCESS::PROCESS (COMMAND* _cmd, BASEUI* _UI)
  : cmd(_cmd), UI(_UI),
    writer_pool(NULL),
#ifdef FREEARC_LIBRARY
    active_dirblock(NULL), active_extractor(NULL),
#endif
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
    fpm_track_status(false), fpm_begin_dispatched(false), fpm_end_dispatched(false),
    fpm_start_ms(0), fpm_entries(0), fpm_files(0), fpm_dirs(0), fpm_skipped(0), fpm_orig_bytes(0),
#endif
    dir(NULL), writtenBytes(0), totalReadBytes(0)
{
  CurrentProcess = this;
  run();
}

void PROCESS::run ()
{
  cmd->Prepare();
  int threads = (cmd->custom_threads > 0 ? cmd->custom_threads : GetProcessorsCount());
  SetCompressionThreads (threads);

#ifndef FREEARC_SFX_MINI
  if (cmd->verify_checksum_mode != CHECKSUM_VERIFY_NONE && !cmd->list_cmd()) {
    ChecksumResultCode csum_status = CHECKSUM_OK;
    std::string csum_summary, csum_err;
    if (!verify_archive_checksum(cmd->arcname, cmd->verify_checksum_mode,
                                 csum_status, csum_summary, csum_err)) {
      int err_code = (csum_status == CHECKSUM_ERR_MISSING ||
                      csum_status == CHECKSUM_ERR_READ)
                         ? FREEARC_ERRCODE_READ
                         : FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
#ifdef FREEARC_LIBRARY
      freearc_dll_set_errcode(err_code);
#else
      (void)err_code;
#endif
      CHECK(false, (s, "%s", csum_err.c_str()));
    }
#if !defined(FREEARC_LIBRARY) && !defined(FREEARC_GUI)
    if (cmd->silent == 0 && !cmd->to_stdout && !csum_summary.empty()) {
      printf("Checksum OK: %s\n", csum_summary.c_str());
    }
#endif
  }
#endif

  arcinfo.arcfile.open (cmd->arcname, READ_MODE);
  arcinfo.read_structure();
#ifdef FREEARC_SFX
  if (!cmd->list_cmd()) {
    bool first_is_hdr = (arcinfo.control_blocks_descriptors.size > 0 &&
                         arcinfo.control_blocks_descriptors[0].type == HEADER_BLOCK);
    std::string embed_err;
    CHECK(sfx_embed_cls_prepare(arcinfo.arcfile, arcinfo.SFXSize, embed_err, first_is_hdr),
          (s, "%s", embed_err.c_str()));
  }
#endif
  if (!UI->AllowProcessing (cmd->cmd, cmd->to_stdout ? 2 : cmd->silent, MYFILE(cmd->arcname).displayname(), &arcinfo.arcComment[0], arcinfo.arcComment.size, cmd->outpath.utf8name)) {
    cmd->ok = FALSE;  return;
  }
  if (cmd->cmd!='t' && !cmd->to_stdout) {
    outfile.SetBaseDir (UI->GetOutDir());
    dir_cache.set_base_dir (UI->GetOutDir());
  }

  writtenBytes = 0;
  totalReadBytes = 0;
  if (cmd->list_cmd())     UI->ListHeader (*cmd);
  else if (!cmd->to_stdout) UI->BeginProgress (arcinfo.arcfile.size());

#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
  fpm_start_ms = fpm_host_now_ms();
  fpm_entries = fpm_files = fpm_dirs = fpm_skipped = fpm_orig_bytes = 0;
  fpm_track_status = false;
  fpm_begin_dispatched = false;
  fpm_end_dispatched = false;
  bool fpm_active = (fpm_host_has_plugins() != 0);
  if (fpm_active) {
    fpm_host_set_quiet(cmd->silent ? 1 : 0);
    fpm_start_ms = fpm_host_now_ms();
    int lrc = fpm_host_load_all();
    CHECK(lrc == 0, (s, "ERROR: failed to initialize FPM plugin(s) (%d)", lrc));
    FpmArchiveInfo ainfo;
    memset(&ainfo, 0, sizeof(ainfo));
    ainfo.struct_size = (uint32_t)sizeof(ainfo);
    ainfo.cmd = (int32_t)cmd->cmd;
    ainfo.flags = FPM_ARC_FLAG_SOLID;
    if (arcinfo.SFXSize > 0) ainfo.flags |= FPM_ARC_FLAG_SFX;
    if (arcinfo.arcfile.num_vols > 1) ainfo.flags |= FPM_ARC_FLAG_MULTIVOL;
    ainfo.volume_count = (arcinfo.arcfile.num_vols > 0) ? (uint32_t)arcinfo.arcfile.num_vols : 1U;
    ainfo.archive_size = (uint64_t)arcinfo.arcfile.size();
    ainfo.archive_path = cmd->arcname;
    ainfo.method = "";
    int brc = fpm_host_archive_begin(&ainfo);
    CHECK(brc == 0, (s, "ERROR: FPM archive-begin hook failed (%d)", brc));
    fpm_begin_dispatched = true;
  }
#endif

  if (!cmd->list_cmd() && cmd->cmd != 't' && !cmd->to_stdout && (cmd->yes || cmd->no)) {
    int nwriters = (threads >= 4) ? 4 : mymax(2, threads);
    writer_pool = new AsyncWriterPool(&dir_cache);
    writer_pool->start(nwriters);
    if (!writer_pool->is_started()) {
      delete writer_pool;
      writer_pool = NULL;
    }
  }

#ifndef _WIN32
  std::vector<std::pair<std::string, std::string> > created_symlinks;
#endif
  std::unordered_set<std::string> async_seen_paths;
  iterate_array (i, arcinfo.control_blocks_descriptors) {
    BLOCK& block_descriptor = arcinfo.control_blocks_descriptors[i];
    if (block_descriptor.type == DIR_BLOCK) {
#ifdef FREEARC_LIBRARY
      delete active_dirblock;
      active_dirblock = new DIRECTORY_BLOCK (arcinfo);
      active_dirblock->read (block_descriptor);
      DIRECTORY_BLOCK &dirblock = *active_dirblock;
#else
      DIRECTORY_BLOCK dirblock (arcinfo, block_descriptor);
#endif
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
      if (fpm_active && !cmd->list_cmd() && cmd->cmd != 't' && !cmd->to_stdout) {
        fpm_status_vec.assign((size_t)dirblock.total_files, (uint8_t)FPM_STATUS_SKIPPED);
        fpm_track_status = true;
      } else {
        fpm_track_status = false;
      }
#endif
      if (cmd->list_cmd())
        UI->ListFiles (&dirblock, *cmd);
      else {
        bool can_overwrite_non_interactive = (cmd->yes || cmd->no);
        bool has_dups = (cmd->cmd != 't' && !cmd->to_stdout) ? HasUnsafeOrDupAsyncPaths(&dirblock, cmd, &async_seen_paths) : false;
        bool use_async_writer = (!cmd->to_stdout && cmd->cmd != 't' && can_overwrite_non_interactive && !has_dups);
        if (has_dups && writer_pool) {
          std::string werr;
          CHECK(writer_pool->wait_empty(&werr), (s, "%s", werr.c_str()));
        }
        bool use_parallel_blocks = (!cmd->to_stdout && (cmd->cmd == 't' || (can_overwrite_non_interactive && !has_dups)) &&
                                    dirblock.data_block.size > 1 && threads >= 2);
        if (use_parallel_blocks) {
          ExtractDirBlockParallel(&dirblock, use_async_writer);
        } else {
          AsyncWriterPool *saved_pool = writer_pool;
          if (!use_async_writer) writer_pool = NULL;
          iterate_array (b, dirblock.data_block)
            ExtractFiles (&dirblock, b);
          writer_pool = saved_pool;
        }
#ifndef _WIN32
        if (cmd->cmd != 't' && cmd->cmd != 'e' && !cmd->to_stdout) {
          const char *out_base_sym = UI->GetOutDir();
          char sym_rel[MY_FILENAME_MAX * 4];
          for (int fi = 0; fi < dirblock.total_files; fi++) {
            if (!dirblock.issymlink[fi] || !cmd->accept_file(&dirblock, fi))
              continue;
            if (!dirblock.copy_fullname(fi, sym_rel, sizeof(sym_rel)) || !sym_rel[0])
              continue;
            std::string full_sym = (out_base_sym && out_base_sym[0]) ? std::string(out_base_sym) : std::string();
            if (!full_sym.empty()) {
              char last = full_sym[full_sym.size() - 1];
              if (last != '/' && last != '\\')
                full_sym.push_back(PATH_DELIMITER);
            }
            full_sym += sym_rel;
            created_symlinks.push_back(std::make_pair(full_sym, std::string(dirblock.symlink_target[fi])));
          }
        }
#endif
      }
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
      if (fpm_active) {
        if (writer_pool) {
          std::string werr;
          int wcode = FREEARC_ERRCODE_WRITE;
          CHECK(writer_pool->wait_empty(&werr, &wcode),
                (s, "%s", werr.empty() ? "ERROR: async write failed" : werr.c_str()));
        }
        int32_t stg = cmd->list_cmd() ? FPM_STAGE_LIST
                    : (cmd->cmd == 't') ? FPM_STAGE_TEST
                    : FPM_STAGE_EXTRACT;
        const char *out_base = (!cmd->list_cmd() && cmd->cmd != 't' && !cmd->to_stdout)
                                 ? UI->GetOutDir()
                                 : NULL;
        int cur_blk = 0;
        char full_buf[MY_FILENAME_MAX * 4];
        std::string disk_buf;
        for (int fi = 0; fi < dirblock.total_files; fi++) {
          while (cur_blk + 1 < dirblock.num_of_blocks && fi >= dirblock.block_end(cur_blk))
            cur_blk++;
          if (!dirblock.copy_fullname(fi, full_buf, sizeof(full_buf)))
            full_buf[0] = '\0';
          FpmEntryInfo ei;
          memset(&ei, 0, sizeof(ei));
          ei.struct_size = (uint32_t)sizeof(ei);
          ei.stage = stg;
          if (fpm_track_status && (size_t)fi < fpm_status_vec.size())
            ei.status = (int32_t)fpm_status_vec[(size_t)fi];
          else
            ei.status = cmd->accept_file(&dirblock, fi) ? FPM_STATUS_OK : FPM_STATUS_SKIPPED;
          if (ei.status == FPM_STATUS_SKIPPED) fpm_skipped++;
          ei.block_index = cur_blk;
          if (dirblock.isdir[fi]) { ei.flags |= FPM_ENTRY_IS_DIR; fpm_dirs++; }
          else { fpm_files++; fpm_orig_bytes += (uint64_t)dirblock.size[fi]; }
          if (dirblock.issymlink[fi]) ei.flags |= FPM_ENTRY_IS_SYMLINK;
          ei.flags |= FPM_ENTRY_HAS_CRC;
          ei.crc32 = (uint32_t)dirblock.crc[fi];
          if (dirblock.mode[fi] != 0) { ei.flags |= FPM_ENTRY_HAS_MODE; ei.mode = dirblock.mode[fi]; }
          ei.mtime = (int64_t)dirblock.time[fi];
          ei.size = (uint64_t)dirblock.size[fi];
          ei.rel_path = full_buf;
          if (!cmd->list_cmd() && cmd->cmd != 't' && !cmd->to_stdout) {
            const char *xname = (cmd->cmd == 'e') ? dirblock.name[fi] : full_buf;
            if (xname && xname[0]) {
              if (out_base && out_base[0]) {
                disk_buf = out_base;
                char last = disk_buf[disk_buf.size() - 1];
                if (last != '/' && last != '\\')
                  disk_buf.push_back(PATH_DELIMITER);
                disk_buf += xname;
              } else {
                disk_buf = xname;
              }
              ei.disk_path = disk_buf.c_str();
            } else if (dirblock.isdir[fi] && out_base && out_base[0]) {
              disk_buf = out_base;
              ei.disk_path = disk_buf.c_str();
            }
          }
          if (dirblock.issymlink[fi] && dirblock.symlink_target[fi] && dirblock.symlink_target[fi][0])
            ei.symlink_target = dirblock.symlink_target[fi];
          if (cur_blk >= 0 && cur_blk < dirblock.num_of_blocks) {
            const char *mc = dirblock.data_block[cur_blk].compressor;
            if (mc && mc[0]) ei.compressor = mc;
          }
          fpm_entries++;
          int erc = fpm_host_entry(&ei);
          CHECK(erc == 0, (s, "ERROR: FPM entry hook failed (%d)", erc));
        }
      }
#endif
    }
  }

  if (writer_pool) {
    std::string werr;
    int wcode = FREEARC_ERRCODE_WRITE;
    bool ok = writer_pool->wait_empty(&werr, &wcode);
    writer_pool->stop();
    delete writer_pool;
    writer_pool = NULL;
#ifdef FREEARC_LIBRARY
    if (!ok) {
      freearc_dll_set_errcode(wcode);
      cmd->ok = FALSE;
    }
#endif
    CHECK(ok, (s, "%s", werr.empty() ? "ERROR: async write failed" : werr.c_str()));
  }

#ifndef _WIN32
  // Re-validate extracted symlinks after all entries exist (catches reverse-order chains).
  if (!created_symlinks.empty()) {
    const char *out_base_sym = UI->GetOutDir();
    std::string bad_sym;
    for (size_t si = 0; si < created_symlinks.size(); si++) {
      const std::string &sym_path = created_symlinks[si].first;
      const std::string &sym_tgt  = created_symlinks[si].second;
      struct stat lst;
      if (lstat(sym_path.c_str(), &lst) != 0 || !S_ISLNK(lst.st_mode))
        continue;
      char actual[PATH_MAX];
      ssize_t alen = readlink(sym_path.c_str(), actual, sizeof(actual) - 1);
      if (alen <= 0) continue;
      actual[alen] = '\0';
      if (strcmp(actual, sym_tgt.c_str()) != 0)
        continue; // Pre-existing link skipped by -n / user prompt
      if (!is_symlink_target_resolved_under_base(out_base_sym, sym_path.c_str(), actual, true)) {
        unlink(sym_path.c_str());
        if (bad_sym.empty()) bad_sym = sym_path;
      }
    }
    if (!bad_sym.empty()) {
#ifdef FREEARC_LIBRARY
      freearc_dll_set_errcode(FREEARC_ERRCODE_GENERAL);
      cmd->ok = FALSE;
#endif
      CHECK(false, (s, "ERROR: unsafe chained symlink target for %s", bad_sym.c_str()));
    }
  }
#endif

  if (cmd->list_cmd())  UI->ListFooter (*cmd);
  else                  UI->EndProgress (cmd);
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
  if (fpm_active) {
    uint64_t now_ms = fpm_host_now_ms();
    FpmArchiveSummary sum;
    memset(&sum, 0, sizeof(sum));
    sum.struct_size = (uint32_t)sizeof(sum);
    sum.cmd = (int32_t)cmd->cmd;
    sum.exit_code = cmd->ok ? 0 : 1;
    sum.volume_count = (arcinfo.arcfile.num_vols > 0) ? (uint32_t)arcinfo.arcfile.num_vols : 1U;
    sum.elapsed_ms = (now_ms >= fpm_start_ms) ? (now_ms - fpm_start_ms) : 0;
    sum.entry_count = fpm_entries;
    sum.file_count = fpm_files;
    sum.dir_count = fpm_dirs;
    sum.skipped_count = fpm_skipped;
    sum.total_orig_bytes = fpm_orig_bytes;
    sum.total_packed_bytes = (uint64_t)arcinfo.arcfile.size();
    sum.archive_path = cmd->arcname;
    sum.first_volume_path = (arcinfo.arcfile.num_vols > 0 && arcinfo.arcfile.vols && arcinfo.arcfile.vols[0].name)
                              ? arcinfo.arcfile.vols[0].name
                              : cmd->arcname;
    fpm_end_dispatched = true;
    int endrc = fpm_host_archive_end(&sum);
    fpm_host_unload_all();
    CHECK(endrc == 0, (s, "ERROR: FPM archive-end hook failed (%d)", endrc));
  }
#endif
  compressionLib_cleanup();
#ifdef FREEARC_SFX
  sfx_embed_cls_cleanup();
#endif
}

void PROCESS::cleanup_after_abort(int errcode)
{
  cmd->ok = FALSE;
  if (writer_pool) {
    writer_pool->stop();
    delete writer_pool;
    writer_pool = NULL;
  }
  if (outfile.isopen())  outfile.close(), outfile.remove();
  arcinfo.arcfile.tryClose();
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
  if (fpm_host_has_plugins() && !fpm_end_dispatched && fpm_host_load_all() == 0) {
    if (fpm_begin_dispatched) {
      uint64_t now_ms = fpm_host_now_ms();
      FpmArchiveSummary sum;
      memset(&sum, 0, sizeof(sum));
      sum.struct_size = (uint32_t)sizeof(sum);
      sum.cmd = (int32_t)cmd->cmd;
      sum.exit_code = errcode ? errcode : -1;
      sum.volume_count = (arcinfo.arcfile.num_vols > 0) ? (uint32_t)arcinfo.arcfile.num_vols : 1U;
      sum.elapsed_ms = (fpm_start_ms > 0 && now_ms >= fpm_start_ms) ? (now_ms - fpm_start_ms) : 0;
      sum.entry_count = fpm_entries;
      sum.file_count = fpm_files;
      sum.dir_count = fpm_dirs;
      sum.skipped_count = fpm_skipped;
      sum.error_count = 1;
      sum.total_orig_bytes = fpm_orig_bytes;
      sum.total_packed_bytes = (uint64_t)arcinfo.arcfile.size();
      sum.archive_path = cmd->arcname;
      sum.first_volume_path = (arcinfo.arcfile.num_vols > 0 && arcinfo.arcfile.vols && arcinfo.arcfile.vols[0].name)
                                ? arcinfo.arcfile.vols[0].name
                                : cmd->arcname;
      fpm_end_dispatched = true;
      (void)fpm_host_archive_end(&sum);
    }
    fpm_host_unload_all();
  }
#else
  (void)errcode;
#endif
  compressionLib_cleanup();
#ifdef FREEARC_SFX
  sfx_embed_cls_cleanup();
#endif
}

void PROCESS::quit(int errcode)
{
  cleanup_after_abort(errcode);
  UI->Abort (cmd, errcode);
}
