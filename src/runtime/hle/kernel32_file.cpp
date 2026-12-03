// kernel32: handles, guest<->host paths, files, directories, find.
//
// Guest paths are Windows paths. GuestGameDir() (GameConfig::guest_dir)
// maps onto the game install, read-only, with writes going to an overlay
// (see HostPath); any other path maps below the per-user data directory
// ($XDG_DATA_HOME/<id>/drive_c/...), where saves and
// settings end up. Lookups are case-insensitive like NTFS.

#if defined(_WIN32)
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>

#include <cstdint>
#include <cstdio>

// The CRT's file descriptors and POSIX names are close enough for this
// layer; offsets are kept 64-bit for large game archives.
#define open _open
#define read _read
#define write _write
#define close _close
#define lseek _lseeki64
#define fstat _fstat64
#define stat _stat64
#define unlink _unlink
#define access _access
#define dup _dup
#define mkdir(p, m) _mkdir(p)
#define rmdir _rmdir
#define fsync _commit
#define ftruncate(fd, len) _chsize_s(fd, len)
#ifndef O_CLOEXEC
#define O_CLOEXEC _O_BINARY
#endif
#ifndef O_BINARY
#define O_BINARY _O_BINARY
#endif
using ssize_t = intptr_t;
// POSIX positional I/O has no CRT equivalent; a seek and a transfer is
// enough for the overlapped path (one file position per descriptor, as in
// Windows' own ReadFile/WriteFile).
inline ssize_t pread(int fd, void* buf, size_t n, int64_t off) {
  if (lseek(fd, off, SEEK_SET) < 0) return -1;
  return read(fd, buf, static_cast<unsigned>(n));
}
inline ssize_t pwrite(int fd, const void* buf, size_t n, int64_t off) {
  if (lseek(fd, off, SEEK_SET) < 0) return -1;
  return write(fd, buf, static_cast<unsigned>(n));
}
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef O_BINARY
#define O_BINARY 0
#endif
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <system_error>
#include <vector>

#include "runtime/hle/hle.h"
#include "runtime/hle/kernel32_state.h"
#include "runtime/hle/win32.h"
#include "runtime/lazy_mem.h"
#include "runtime/platform.h"
#include "runtime/log.h"

namespace recomp {

namespace {

std::mutex g_handles_mu;
std::map<uint32_t, std::shared_ptr<KObject>> g_handles;
uint32_t g_next_handle = 0x100;

std::mutex g_cwd_mu;
std::string g_cwd;  // guest current directory; empty: GuestGameDir()

struct StdIoObject : KObject {
  explicit StdIoObject(int f) : KObject(Type::StdIo), fd(f) {}
  int fd;
};

struct FileObject;
struct ByteRange {
  const FileObject* owner;
  uint64_t first, end;  // half-open
  bool exclusive;
};
struct FileRanges {
  std::mutex mu;
  std::vector<ByteRange> ranges;
};
std::mutex g_ranges_mu;
std::map<std::string, std::weak_ptr<FileRanges>> g_ranges;

std::shared_ptr<FileRanges> RangesFor(const std::string& key) {
  std::lock_guard<std::mutex> l(g_ranges_mu);
  auto& weak = g_ranges[key];
  auto state = weak.lock();
  if (!state) weak = state = std::make_shared<FileRanges>();
  return state;
}

struct FileObject : KObject {
  FileObject() : KObject(Type::File) {}
  ~FileObject() override {
    if (ranges) {
      std::lock_guard<std::mutex> l(ranges->mu);
      auto& v = ranges->ranges;
      v.erase(std::remove_if(v.begin(), v.end(), [this](const ByteRange& r) {
        return r.owner == this;
      }), v.end());
    }
    if (fd >= 0) close(fd);
  }
  int fd = -1;
  uint32_t access = 0;
  std::shared_ptr<FileRanges> ranges;
};

struct FindObject : KObject {
  FindObject() : KObject(Type::Find) {}
  // Matching entries: host directory and name (as on disk).
  std::vector<std::pair<std::string, std::string>> entries;
  size_t next = 0;
};

uint32_t g_std_handles[3];

std::string UserDataRoot() { return DataDir() + "/drive_c"; }

// Splits a normalised guest path ("C:\a\b") into components after the drive.
std::vector<std::string> Components(const std::string& p) {
  std::vector<std::string> out;
  std::string cur;
  for (size_t i = 3; i <= p.size(); i++) {
    if (i == p.size() || p[i] == '\\') {
      if (cur == "..") {
        if (!out.empty()) out.pop_back();
      } else if (!cur.empty() && cur != ".") {
        out.push_back(cur);
      }
      cur.clear();
    } else {
      cur += p[i];
    }
  }
  return out;
}

// Absolute, normalised guest path: "C:\x\y".
std::string AbsGuest(std::string p) {
  std::replace(p.begin(), p.end(), '/', '\\');
  if (p.size() >= 2 && p[1] == ':') {
    // A drive without a following slash is relative to that drive's cwd,
    // e.g. C:.\data\file.bin is relative to drive C's working directory.
    if (p.size() == 2 || p[2] != '\\') {
      const char drive = char(std::toupper(uint8_t(p[0])));
      const std::string cwd = GuestCurrentDir();
      const std::string base = char(std::toupper(uint8_t(cwd[0]))) == drive
                                   ? cwd : std::string(1, drive) + ":\\";
      p = base + "\\" + p.substr(2);
    }
  } else if (!p.empty() && p[0] == '\\') {
    p = "C:" + p;
  } else {
    p = GuestCurrentDir() + "\\" + p;
  }
  std::string drive = p.substr(0, 3);
  drive[0] = char(std::toupper(drive[0]));
  std::string out = drive;
  auto comps = Components(p);
  for (size_t i = 0; i < comps.size(); i++) {
    if (i) out += '\\';
    out += comps[i];
  }
  return out;
}

// Entries of a host directory, in the host's narrow (Windows-1252) path
// encoding. std::filesystem's narrow paths are UTF-8 on this toolchain, and
// a game data directory may hold names outside it; on Windows the directory
// is opened through its UTF-16 form and the names are converted back.
bool ListHostDir(const std::string& dir, std::vector<std::string>* names) {
  try {
#if defined(_WIN32)
    std::filesystem::directory_iterator it{
        std::filesystem::path(win32::Widen(dir))};
    for (const auto& e : it)
      names->push_back(win32::Narrow(e.path().filename().u16string()));
#else
    std::filesystem::directory_iterator it{std::filesystem::path(dir)};
    for (const auto& e : it) names->push_back(e.path().filename().string());
#endif
    return true;
  } catch (const std::filesystem::filesystem_error&) {
    return false;
  }
}

// Case-insensitive resolution of path components `comps` under host dir
// `root`.
std::string Resolve(const std::string& root, const std::vector<std::string>& comps) {
  std::string cur = root;
  for (size_t i = 0; i < comps.size(); i++) {
    std::string want = comps[i];
    std::string next = cur + "/" + want;
    struct stat st;
    if (stat(next.c_str(), &st) != 0) {
      std::vector<std::string> names;
      if (ListHostDir(cur, &names)) {
        std::string lw = win32::Lower(want);
        for (const std::string& name : names) {
          if (win32::Lower(name) == lw) {
            next = cur + "/" + name;
            break;
          }
        }
      }
    }
    cur = next;
  }
  return cur;
}

}  // namespace

const std::string& GuestGameDir() { return Game().guest_dir; }

std::string GuestExePath() { return GuestGameDir() + "\\" + Game().exe_name; }

std::string GuestCurrentDir() {
  std::lock_guard<std::mutex> l(g_cwd_mu);
  if (!g_cwd.empty()) return g_cwd;
  return Game().current_dir.empty() ? GuestGameDir() : Game().current_dir;
}

namespace {

std::string OverlayRoot() { return DataDir() + "/install"; }

// Components below the guest install directory, or false if g (absolute)
// is not inside it.
bool InstallComponents(const std::string& g, std::vector<std::string>* comps) {
  std::string lg = win32::Lower(g);
  std::string lroot = win32::Lower(GuestGameDir());
  if (lg != lroot && lg.rfind(lroot + "\\", 0) != 0) return false;
  *comps = Components("C:\\" + g.substr(std::min(g.size(), lroot.size() + 1)));
  return true;
}

bool Exists(const std::string& host, struct stat* st = nullptr) {
  struct stat s;
  return stat(host.c_str(), st ? st : &s) == 0;
}

// Copies regular file `from` to `to` (created or truncated).
bool CopyHostFile(const std::string& from, const std::string& to) {
  int in = open(from.c_str(), O_RDONLY | O_CLOEXEC);
  if (in < 0) return false;
  int out = open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (out < 0) {
    close(in);
    return false;
  }
  char buf[65536];
  ssize_t n;
  bool ok = true;
  while ((n = read(in, buf, sizeof buf)) > 0)
    if (write(out, buf, size_t(n)) != n) ok = false;
  close(in);
  close(out);
  return ok && n == 0;
}

}  // namespace

std::string HostPath(const std::string& guest_path, PathAccess access) {
  std::string g = AbsGuest(guest_path);
  if (access == PathAccess::kRead && Game().read_redirect) {
    std::string r = Game().read_redirect(g);
    if (!r.empty()) g = AbsGuest(r);
  }
  std::vector<std::string> comps;
  if (InstallComponents(g, &comps)) {
    std::string over = Resolve(OverlayRoot(), comps);
    if (access == PathAccess::kRead) {
      return Exists(over) ? over : Resolve(g_proc->game_dir, comps);
    }
    // Mirror the parent directory into the overlay if the guest sees it.
    std::string parent = over.substr(0, over.find_last_of('/'));
    std::vector<std::string> pcomps(comps.begin(), comps.end() - (comps.empty() ? 0 : 1));
    struct stat st;
    if (!Exists(parent) && Exists(Resolve(g_proc->game_dir, pcomps), &st) &&
        S_ISDIR(st.st_mode))
      MakeDirs(parent);
    std::string inst = Resolve(g_proc->game_dir, comps);
    if (access == PathAccess::kUpdate && !Exists(over) && Exists(inst, &st) &&
        S_ISREG(st.st_mode))
      CopyHostFile(inst, over);
    return over;
  }
  // Everything else lives in the per-user tree, by drive letter.
  std::string root = UserDataRoot();
  if (g[0] != 'C') root += std::string("/drive_") + char(std::tolower(g[0]));
  return Resolve(root, Components(g));
}

std::vector<std::string> HostDirs(const std::string& guest_dir) {
  std::string g = AbsGuest(guest_dir);
  std::vector<std::string> comps;
  if (!InstallComponents(g, &comps)) return {HostPath(g)};
  return {Resolve(OverlayRoot(), comps), Resolve(g_proc->game_dir, comps)};
}

std::string NarrowPath(const std::u16string& path) {
  for (char16_t ch : path) {
    bool ok;
    win32::UnicodeToCp1252(ch, &ok);
    if (!ok) FatalF("path with a character outside Windows-1252 (U+%04X): not supported", unsigned(ch));
  }
  return win32::Narrow(path);
}

uint32_t NewHandle(std::shared_ptr<KObject> obj) {
  std::lock_guard<std::mutex> l(g_handles_mu);
  uint32_t h = g_next_handle;
  g_next_handle += 4;
  g_handles[h] = std::move(obj);
  return h;
}

std::shared_ptr<KObject> GetHandle(uint32_t h) {
  std::lock_guard<std::mutex> l(g_handles_mu);
  auto it = g_handles.find(h);
  return it == g_handles.end() ? nullptr : it->second;
}

int FileFd(KObject* o) {
  if (o->type == KObject::Type::File) return static_cast<FileObject*>(o)->fd;
  if (o->type == KObject::Type::StdIo) return static_cast<StdIoObject*>(o)->fd;
  return -1;
}

bool CloseHandleValue(uint32_t h) {
  // Drop the last reference outside the handle-table mutex: a file's
  // destructor takes its range mutex, and I/O may signal another handle.
  std::shared_ptr<KObject> object;
  {
    std::lock_guard<std::mutex> l(g_handles_mu);
    auto it = g_handles.find(h);
    if (it == g_handles.end()) return false;
    object = std::move(it->second);
    g_handles.erase(it);
  }
  return true;
}

namespace hle {
namespace {

using namespace win32;

constexpr uint32_t kInvalidHandle = 0xFFFFFFFF;
constexpr uint32_t kVolumeSerial = 0x1DEADD51;  // drive C:

// FILETIME from a POSIX time.
void PutFileTime(gaddr va, const timespec& ts) {
  Wr64(va, uint64_t(ts.tv_sec) * 10000000ull + uint64_t(ts.tv_nsec) / 100 +
               kFileTimeUnixEpoch);
}

uint32_t AttributesOf(const struct stat& st, const std::string& name) {
  uint32_t a = S_ISDIR(st.st_mode) ? 0x10 : 0x80;  // DIRECTORY : NORMAL
  if (!(st.st_mode & S_IWUSR)) a = (a & ~0x80u) | 0x01;  // READONLY
  if (!name.empty() && name[0] == '.' && name != "." && name != "..")
    a |= 0x02;  // HIDDEN
  return a;
}

uint32_t ErrnoToWin(int e) {
  switch (e) {
    case ENOENT: return kErrorFileNotFound;
    case ENOTDIR: return kErrorPathNotFound;
    case EACCES:
    case EPERM: return kErrorAccessDenied;
    case EEXIST: return kErrorFileExists;
    default: return kErrorAccessDenied;
  }
}

std::string WidePath(gaddr p) { return NarrowPath(GWStr(p)); }

HLE64("kernel32.dll", GetStdHandle, 1) {
  int32_t which = int32_t(Arg(c, 0));
  int idx = which == -10 ? 0 : which == -11 ? 1 : which == -12 ? 2 : -1;
  if (idx < 0) return HandleRet(kInvalidHandle);
  if (!g_std_handles[idx])
    g_std_handles[idx] = NewHandle(std::make_shared<StdIoObject>(idx));
  return HandleRet(g_std_handles[idx]);
}

HLE("kernel32.dll", SetStdHandle, 2) { return 1; }

HLE("kernel32.dll", GetFileType, 1) {
  auto o = GetHandle(Arg(c, 0));
  if (!o) {
    SetLastError(kErrorInvalidHandle);
    return 0;  // FILE_TYPE_UNKNOWN
  }
  return o->type == KObject::Type::StdIo ? 2 : 1;  // CHAR : DISK
}

HLE64("kernel32.dll", CloseHandle, 1) {
  if (!CloseHandleValue(Arg(c, 0))) {
    SetLastError(kErrorInvalidHandle);
    return 0;
  }
  return 1;
}

HLE("kernel32.dll", DuplicateHandle, 7) {
  auto o = GetHandle(Arg(c, 1));
  if (!o) {
    SetLastError(kErrorInvalidHandle);
    return 0;
  }
  if (Arg(c, 3)) Wr32(Arg(c, 3), NewHandle(o));
  return 1;
}

// CreateFile(path, access, share, security, disposition, flags, template).
// Dev aid: <ID>_FILE_LOG=1 logs every CreateFile with the time since start
// (without the cost of a full trace).
bool FileLog() {
  static const bool on = [] {
    const char* e = Env("FILE_LOG");
    return e && *e == '1';
  }();
  return on;
}

uint32_t CreateFile(Ctx& c, const std::string& gpath) {
  uint32_t access = uint32_t(Arg(c, 1)), disp = uint32_t(Arg(c, 4));
  if (FileLog())
    std::fprintf(stderr, "file: %8.2f %s%s\n", TickCount() / 1000.0, gpath.c_str(),
                 (access & 0x40000000) ? " (write)" : "");
  std::string path = HostPath(gpath);
  bool write = access & 0x40000000;  // GENERIC_WRITE
  bool read = access & 0x80000000;   // GENERIC_READ
  int flags = write ? (read ? O_RDWR : O_WRONLY) : O_RDONLY;
  struct stat st;
  bool exists = stat(path.c_str(), &st) == 0;
  // Writes never touch the install (see HostPath): truncating opens get a
  // fresh overlay file, others a copy of the install's.
  if (write && !(exists && S_ISDIR(st.st_mode)))
    path = HostPath(gpath, disp == 2 || disp == 5 || !exists ? PathAccess::kWrite
                                                             : PathAccess::kUpdate);
  switch (disp) {
    case 1: if (exists) { SetLastError(kErrorFileExists); return kInvalidHandle; }
            flags |= O_CREAT; break;                  // CREATE_NEW
    case 2: flags |= O_CREAT | O_TRUNC; break;        // CREATE_ALWAYS
    case 3: break;                                    // OPEN_EXISTING
    case 4: flags |= O_CREAT; break;                  // OPEN_ALWAYS
    case 5: flags |= O_TRUNC; break;                  // TRUNCATE_EXISTING
  }
  if (exists && S_ISDIR(st.st_mode)) {
    SetLastError(kErrorAccessDenied);
    return kInvalidHandle;
  }
  if (flags & O_CREAT) {
    // Make sure the parent exists in the per-user tree.
    MakeDirs(path.substr(0, path.find_last_of('/')));
  }
  int fd = open(path.c_str(), flags | O_CLOEXEC, 0644);
  if (fd < 0) {
    RECOMP_TRACE("  CreateFile(%s) -> %s: %s\n", gpath.c_str(), path.c_str(),
              std::strerror(errno));
    SetLastError(ErrnoToWin(errno));
    return kInvalidHandle;
  }
  RECOMP_TRACE("  CreateFile(%s) -> %s\n", gpath.c_str(), path.c_str());
  auto f = std::make_shared<FileObject>();
  f->fd = fd;
  f->access = access;
  // The guest sees one logical file even when writes create an overlay.
  f->ranges = RangesFor(win32::Lower(AbsGuest(gpath)));
  SetLastError(exists && (disp == 2 || disp == 4) ? kErrorAlreadyExists : 0);
  return NewHandle(f);
}

HLE64("kernel32.dll", CreateFileA, 7) { return HandleRet(CreateFile(c, GStr(Arg(c, 0)))); }
HLE64("kernel32.dll", CreateFileW, 7) { return HandleRet(CreateFile(c, WidePath(Arg(c, 0)))); }

int FdOf(uint64_t h) {
  auto o = GetHandle(h);
  return o ? FileFd(o.get()) : -1;
}

// Keep a handle alive across I/O and serialize operations on the same
// guest file. Lock enforcement is guest-local: it never locks the retail
// install on behalf of an overlay save.
struct FileAccess {
  std::shared_ptr<KObject> object;
  FileObject* file = nullptr;
  std::unique_lock<std::mutex> lock;
  int fd = -1;
  explicit FileAccess(uint32_t handle) : object(GetHandle(handle)) {
    if (!object) return;
    fd = FileFd(object.get());
    if (object->type == KObject::Type::File) {
      file = static_cast<FileObject*>(object.get());
      if (file->ranges) lock = std::unique_lock<std::mutex>(file->ranges->mu);
    }
  }
  bool Allowed(uint64_t at, uint64_t count, bool write) const {
    if (!count || !file || !file->ranges) return true;
    if (count > UINT64_MAX - at) return false;
    for (const auto& r : file->ranges->ranges) {
      if (at >= r.end || r.first >= at + count) continue;
      if (r.exclusive ? r.owner != file : write) return false;
    }
    return true;
  }
  bool Check(uint32_t count, bool write, gaddr ovl = 0) const {
    if (!file || !file->ranges || file->ranges->ranges.empty() || !count) return true;
    int64_t at = ovl ? int64_t(uint64_t(Rd32(ovl + 8)) | uint64_t(Rd32(ovl + 12)) << 32)
                     : lseek(fd, 0, SEEK_CUR);
    if (at < 0) { SetLastError(kErrorInvalidParameter); return false; }
    if (!Allowed(uint64_t(at), count, write)) { SetLastError(33); return false; }
    return true;
  }
};

// OVERLAPPED { Internal, InternalHigh, Offset, OffsetHigh, hEvent }:
// ReadFile/WriteFile with one transfer at its offset at once and complete
// synchronously (allowed for overlapped handles too): the status and count
// go into the OVERLAPPED and its event is set. The file pointer ends after
// the transfer, as for a handle opened without FILE_FLAG_OVERLAPPED.
constexpr uint32_t kErrorHandleEof = 38, kStatusEndOfFile = 0xC0000011;
uint64_t OverlappedTransfer(int fd, gaddr buf, uint32_t n, gaddr out, gaddr ovl, bool write) {
  const int64_t at = int64_t(uint64_t(Rd32(ovl + 8)) | uint64_t(Rd32(ovl + 12)) << 32);
  lazy::Touch(buf, n);
  ssize_t r = n ? (write ? pwrite(fd, GPtr(buf), n, at) : pread(fd, GPtr(buf), n, at)) : 0;
  if (r < 0) {
    SetLastError(ErrnoToWin(errno));
    return 0;
  }
  lseek(fd, at + r, SEEK_SET);
  const bool eof = !write && n && r == 0;
  Wr32(ovl + 0, eof ? kStatusEndOfFile : 0);
  Wr32(ovl + 4, uint32_t(r));
  if (out) Wr32(out, uint32_t(r));
  if (uint32_t ev = Rd32(ovl + 16)) SignalEventHandle(ev, false);
  if (eof) {
    SetLastError(kErrorHandleEof);
    return 0;
  }
  return 1;
}

HLE64("kernel32.dll", ReadFile, 5) {
  FileAccess file(uint32_t(Arg(c, 0)));
  int fd = file.fd;
  gaddr buf = Arg(c, 1), out = Arg(c, 3);
  uint32_t n = uint32_t(Arg(c, 2));
  if (fd < 0) {
    SetLastError(kErrorInvalidHandle);
    return 0;
  }
  if (Arg(c, 4)) {
    if (g_proc->x64) FatalF("ReadFile with OVERLAPPED is not supported in x64 guests");
    if (!file.Check(n, false, Arg(c, 4))) { if (out) Wr32(out, 0); return 0; }
    return OverlappedTransfer(fd, buf, n, out, Arg(c, 4), false);
  }
  if (!file.Check(n, false)) { if (out) Wr32(out, 0); return 0; }
  lazy::Touch(buf, n);  // the kernel does not fault on lazy pages
  ssize_t r = n ? read(fd, GPtr(buf), n) : 0;
  if (r < 0) {
    SetLastError(ErrnoToWin(errno));
    return 0;
  }
  if (out) Wr32(out, uint32_t(r));
  return 1;
}

// User APCs: completion routines of ReadFileEx, queued per guest thread and
// run by that thread's next alertable wait (SleepEx).
struct UserApc {
  uint32_t routine, error, bytes, overlapped;
};
std::mutex g_apc_mu;
std::map<uint32_t, std::vector<UserApc>> g_apcs;  // by thread id

}  // namespace

int HostFileFd(uint32_t handle) { return FdOf(handle); }

bool RunUserApcs(Ctx& c) {
  std::vector<UserApc> q;
  {
    std::lock_guard<std::mutex> l(g_apc_mu);
    auto it = g_apcs.find(CurrentThread()->tid);
    if (it == g_apcs.end() || it->second.empty()) return false;
    q.swap(it->second);
  }
  for (const UserApc& a : q) CallGuest(c, a.routine, {a.error, a.bytes, a.overlapped});
  return true;
}

namespace {

// (hFile, lpBuffer, nNumberOfBytesToRead, lpOverlapped, lpCompletionRoutine):
// the read is done at once, at the OVERLAPPED's offset; its completion
// routine runs at the thread's next alertable wait, as on Windows. Reading
// at or past the end completes with ERROR_HANDLE_EOF.
HLE("kernel32.dll", ReadFileEx, 5) {
  FileAccess file(uint32_t(Arg(c, 0)));
  int fd = file.fd;
  gaddr buf = Arg(c, 1), ovl = Arg(c, 3);
  uint32_t n = uint32_t(Arg(c, 2)), routine = uint32_t(Arg(c, 4));
  if (fd < 0 || !ovl) {
    SetLastError(kErrorInvalidHandle);
    return 0;
  }
  if (!file.Check(n, false, ovl)) return 0;
  int64_t at = int64_t(uint64_t(Rd32(ovl + 8)) | uint64_t(Rd32(ovl + 12)) << 32);
  lazy::Touch(buf, n);
  ssize_t r = n ? pread(fd, GPtr(buf), n, at) : 0;
  if (r < 0) {
    SetLastError(ErrnoToWin(errno));
    return 0;
  }
  uint32_t err = (n && r == 0) ? kErrorHandleEof : 0;
  Wr32(ovl + 0, err ? kStatusEndOfFile : 0);  // Internal: the status
  Wr32(ovl + 4, uint32_t(r));                 // InternalHigh: bytes
  {
    std::lock_guard<std::mutex> l(g_apc_mu);
    g_apcs[CurrentThread()->tid].push_back({routine, err, uint32_t(r), uint32_t(ovl)});
  }
  SetLastError(0);
  return 1;
}

HLE64("kernel32.dll", WriteFile, 5) {
  FileAccess file(uint32_t(Arg(c, 0)));
  int fd = file.fd;
  gaddr buf = Arg(c, 1), out = Arg(c, 3);
  uint32_t n = uint32_t(Arg(c, 2));
  if (fd < 0) {
    SetLastError(kErrorInvalidHandle);
    return 0;
  }
  if (Arg(c, 4)) {
    if (g_proc->x64) FatalF("WriteFile with OVERLAPPED is not supported in x64 guests");
    if (!file.Check(n, true, Arg(c, 4))) { if (out) Wr32(out, 0); return 0; }
    return OverlappedTransfer(fd, buf, n, out, Arg(c, 4), true);
  }
  if (!file.Check(n, true)) { if (out) Wr32(out, 0); return 0; }
  lazy::Touch(buf, n);
  ssize_t r = n ? write(fd, GPtr(buf), n) : 0;
  if (r < 0) {
    SetLastError(ErrnoToWin(errno));
    return 0;
  }
  if (out) Wr32(out, uint32_t(r));
  return 1;
}

// GetOverlappedResult(file, ovl, &bytes, wait): transfers complete at once.
HLE("kernel32.dll", GetOverlappedResult, 4) {
  const gaddr ovl = Arg(c, 1);
  if (Arg(c, 2)) Wr32(Arg(c, 2), Rd32(ovl + 4));
  if (Rd32(ovl) == kStatusEndOfFile) {
    SetLastError(kErrorHandleEof);
    return 0;
  }
  return 1;
}

HLE64("kernel32.dll", SetFilePointer, 4) {
  FileAccess file(uint32_t(Arg(c, 0)));
  int fd = file.fd;
  int64_t dist = int32_t(Arg(c, 1));
  gaddr hi = Arg(c, 2);
  uint32_t method = uint32_t(Arg(c, 3));
  if (hi) dist = int64_t((uint64_t(Rd32(hi)) << 32) | uint32_t(Arg(c, 1)));
  if (fd < 0) {
    SetLastError(kErrorInvalidHandle);
    return 0xFFFFFFFF;
  }
  int64_t r = lseek(fd, dist, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
  if (r < 0) {
    SetLastError(kErrorInvalidParameter);
    return 0xFFFFFFFF;
  }
  if (hi) Wr32(hi, uint32_t(uint64_t(r) >> 32));
  SetLastError(0);
  return uint32_t(r);
}

// (hFile, LARGE_INTEGER liDistanceToMove, PLARGE_INTEGER lpNewFilePointer,
// dwMoveMethod). The LARGE_INTEGER takes two stack slots on x86, one
// register on x64.
HLE64("kernel32.dll", SetFilePointerEx, 5) {
  FileAccess file(uint32_t(Arg(c, 0)));
  int fd = file.fd;
  const int k = g_proc->x64 ? 0 : 1;
  int64_t dist = g_proc->x64 ? int64_t(Arg(c, 1))
                             : int64_t((uint64_t(Arg(c, 2)) << 32) | uint32_t(Arg(c, 1)));
  gaddr out = Arg(c, 2 + k);
  uint32_t method = uint32_t(Arg(c, 3 + k));
  if (fd < 0) {
    SetLastError(kErrorInvalidHandle);
    return 0;
  }
  int64_t r = lseek(fd, dist, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
  if (r < 0) {
    SetLastError(kErrorInvalidParameter);
    return 0;
  }
  if (out) {
    Wr32(out, uint32_t(r));
    Wr32(out + 4, uint32_t(uint64_t(r) >> 32));
  }
  return 1;
}

HLE("kernel32.dll", SetEndOfFile, 1) {
  int fd = FdOf(Arg(c, 0));
  int64_t pos = fd < 0 ? -1 : lseek(fd, 0, SEEK_CUR);
  if (pos < 0 || ftruncate(fd, pos) != 0) {
    SetLastError(fd < 0 ? kErrorInvalidHandle : ErrnoToWin(errno));
    return 0;
  }
  return 1;
}

// Synchronous guest-local byte ranges. DuplicateHandle shares the same
// FileObject, so its ranges live until the final duplicate closes.
// A conflicting LockFileEx fails immediately even without FAIL_IMMEDIATELY:
// asynchronous waiting/cancellation and cross-process locks are not modeled.
uint64_t RangeWord(uint64_t low, uint64_t high) {
  return uint32_t(low) | (uint64_t(uint32_t(high)) << 32);
}
uint32_t FileRange(uint32_t handle, uint64_t first, uint64_t count,
                   bool unlock, bool exclusive) {
  FileAccess f(handle);
  if (!f.file || !f.file->ranges) { SetLastError(kErrorInvalidHandle); return 0; }
  if (!(f.file->access & 0xC0000000u)) { SetLastError(kErrorAccessDenied); return 0; }
  // Windows accepts a zero-length lock and its matching zero-length
  // unlock. Keep the same bookkeeping; a zero-length range never overlaps
  // another (the conflict tests are strict), and normal I/O is unaffected.
  if (count > UINT64_MAX - first) { SetLastError(kErrorInvalidParameter); return 0; }
  auto& v = f.file->ranges->ranges;
  const uint64_t end = first + count;
  if (unlock) {
    auto i = std::find_if(v.begin(), v.end(), [&](const ByteRange& r) {
      return r.owner == f.file && r.first == first && r.end == end;
    });
    if (i == v.end()) { SetLastError(158); return 0; }  // ERROR_NOT_LOCKED
    v.erase(i);
    return 1;
  }
  for (const auto& r : v) {
    if (first >= r.end || r.first >= end) continue;
    if (exclusive || (r.exclusive && r.owner != f.file)) {
      SetLastError(33);  // ERROR_LOCK_VIOLATION
      return 0;
    }
  }
  v.push_back({f.file, first, end, exclusive});
  return 1;
}
HLE("kernel32.dll", LockFile, 5) {
  return FileRange(Arg(c, 0), RangeWord(Arg(c, 1), Arg(c, 2)),
                   RangeWord(Arg(c, 3), Arg(c, 4)), false, true);
}
HLE("kernel32.dll", UnlockFile, 5) {
  return FileRange(Arg(c, 0), RangeWord(Arg(c, 1), Arg(c, 2)),
                   RangeWord(Arg(c, 3), Arg(c, 4)), true, true);
}
HLE("kernel32.dll", LockFileEx, 6) {
  const uint32_t flags = Arg(c, 1), ovl = Arg(c, 5);
  if (!ovl || Arg(c, 2) || (flags & ~3u)) { SetLastError(kErrorInvalidParameter); return 0; }
  const auto ok = FileRange(Arg(c, 0), RangeWord(Rd32(ovl + 8), Rd32(ovl + 12)),
                            RangeWord(Arg(c, 3), Arg(c, 4)), false, (flags & 2) != 0);
  if (ok) {
    Wr32(ovl, 0); Wr32(ovl + 4, 0);
    if (uint32_t ev = Rd32(ovl + 16) & ~1u) SignalEventHandle(ev, false);
  }
  return ok;
}
HLE("kernel32.dll", UnlockFileEx, 5) {
  const uint32_t ovl = Arg(c, 4);
  if (!ovl || Arg(c, 1)) { SetLastError(kErrorInvalidParameter); return 0; }
  return FileRange(Arg(c, 0), RangeWord(Rd32(ovl + 8), Rd32(ovl + 12)),
                   RangeWord(Arg(c, 2), Arg(c, 3)), true, true);
}

HLE("kernel32.dll", GetFileSize, 2) {
  int fd = FdOf(Arg(c, 0));
  struct stat st;
  if (fd < 0 || fstat(fd, &st) != 0) {
    SetLastError(kErrorInvalidHandle);
    return 0xFFFFFFFF;
  }
  if (Arg(c, 1)) Wr32(Arg(c, 1), uint32_t(uint64_t(st.st_size) >> 32));
  return uint32_t(st.st_size);
}

HLE64("kernel32.dll", GetFileSizeEx, 2) {
  int fd = FdOf(Arg(c, 0));
  struct stat st;
  if (fd < 0 || fstat(fd, &st) != 0) {
    SetLastError(kErrorInvalidHandle);
    return 0;
  }
  Wr64(Arg(c, 1), uint64_t(st.st_size));
  return 1;
}

HLE("kernel32.dll", GetFileTime, 4) {
  int fd = FdOf(Arg(c, 0));
  struct stat st;
  if (fd < 0 || fstat(fd, &st) != 0) {
    SetLastError(kErrorInvalidHandle);
    return 0;
  }
  if (Arg(c, 1)) PutFileTime(Arg(c, 1), platform::StatModifyTime(st));
  if (Arg(c, 2)) PutFileTime(Arg(c, 2), platform::StatAccessTime(st));
  if (Arg(c, 3)) PutFileTime(Arg(c, 3), platform::StatModifyTime(st));
  return 1;
}

// File times are not changed (the overlay keeps host times); reported done.
HLE("kernel32.dll", SetFileTime, 4) {
  if (FdOf(Arg(c, 0)) < 0) {
    SetLastError(kErrorInvalidHandle);
    return 0;
  }
  return 1;
}

HLE64("kernel32.dll", FlushFileBuffers, 1) {
  int fd = FdOf(Arg(c, 0));
  if (fd >= 0) fsync(fd);
  return 1;
}

// The host file behind guest path g: false (last error set) if none.
bool StatGuest(const std::string& g, struct stat* st, uint32_t* attrs) {
  std::string path = HostPath(g);
  if (stat(path.c_str(), st) != 0) {
    SetLastError(ErrnoToWin(errno));
    return false;
  }
  *attrs = AttributesOf(*st, path.substr(path.find_last_of('/') + 1));
  return true;
}

uint32_t GetFileAttributes(const std::string& g) {
  struct stat st;
  uint32_t a;
  return StatGuest(g, &st, &a) ? a : 0xFFFFFFFF;
}
HLE64("kernel32.dll", GetFileAttributesA, 1) { return GetFileAttributes(GStr(Arg(c, 0))); }

// OpenFile(name, OFSTRUCT*, style): only OF_EXIST (0x4000), the existence
// test; OFSTRUCT { cBytes, fFixedDisk, nErrCode, reserved[4], szPathName[128] }.
HLE("kernel32.dll", OpenFile, 3) {
  const std::string name = GStr(Arg(c, 0));
  const gaddr of = Arg(c, 1);
  const uint32_t style = Arg(c, 2);
  if (!(style & 0x4000)) FatalF("OpenFile(%s): style %X not supported", name.c_str(), style);
  std::memset(GPtr(of), 0, 136);
  Wr8(of, 136);
  Wr8(of + 1, 1);
  if (GetFileAttributes(name) == 0xFFFFFFFF) {
    Wr16(of + 2, uint16_t(kErrorFileNotFound));
    SetLastError(kErrorFileNotFound);
    return 0xFFFFFFFF;  // HFILE_ERROR
  }
  PutStr(of + 8, AbsGuest(name).substr(0, 127));
  return 1;
}
HLE64("kernel32.dll", GetFileAttributesW, 1) { return GetFileAttributes(WidePath(Arg(c, 0))); }

// GetFileAttributesExW(path, GetFileExInfoStandard, WIN32_FILE_ATTRIBUTE_DATA*).
HLE64("kernel32.dll", GetFileAttributesExW, 3) {
  if (Arg(c, 1) != 0) FatalF("GetFileAttributesExW: info level %llu", (unsigned long long)Arg(c, 1));
  struct stat st;
  uint32_t a;
  if (!StatGuest(WidePath(Arg(c, 0)), &st, &a)) return 0;
  gaddr d = Arg(c, 2);
  Wr32(d + 0, a);
  PutFileTime(d + 4, platform::StatModifyTime(st));   // creation
  PutFileTime(d + 12, platform::StatAccessTime(st));  // access
  PutFileTime(d + 20, platform::StatModifyTime(st));  // write
  Wr32(d + 28, uint32_t(uint64_t(st.st_size) >> 32));
  Wr32(d + 32, uint32_t(st.st_size));
  return 1;
}

// GetFileInformationByHandle(h, BY_HANDLE_FILE_INFORMATION*). The volume
// serial is GetVolumeInformation's; the file index the host inode.
HLE64("kernel32.dll", GetFileInformationByHandle, 2) {
  auto o = GetHandle(Arg(c, 0));
  struct stat st;
  if (!o || o->type != KObject::Type::File || fstat(FileFd(o.get()), &st) != 0) {
    SetLastError(kErrorInvalidHandle);
    return 0;
  }
  gaddr d = Arg(c, 1);
  Wr32(d + 0, AttributesOf(st, {}));
  PutFileTime(d + 4, platform::StatModifyTime(st));
  PutFileTime(d + 12, platform::StatAccessTime(st));
  PutFileTime(d + 20, platform::StatModifyTime(st));
  Wr32(d + 28, kVolumeSerial);
  Wr32(d + 32, uint32_t(uint64_t(st.st_size) >> 32));
  Wr32(d + 36, uint32_t(st.st_size));
  Wr32(d + 40, uint32_t(st.st_nlink));
  Wr32(d + 44, uint32_t(uint64_t(st.st_ino) >> 32));
  Wr32(d + 48, uint32_t(st.st_ino));
  return 1;
}

// ---- profile files --------------------------------------------------------
// GetPrivateProfileStringA reads the guest's .ini files (Windows'
// GetPrivateProfileString): sections and keys compare case-insensitively
// (ASCII), surrounding spaces and tabs are trimmed, a value may be quoted.
// Writing is limited to the global flush used to refresh a profile cache;
// profile edits and enumeration (null section or key) are unsupported.
std::string_view TrimProfile(std::string_view s) {
  const size_t first = s.find_first_not_of(" \t");
  if (first == std::string_view::npos) return {};
  return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

bool ProfileNameIs(std::string_view a, std::string_view b) {
  return win32::Lower(std::string(a)) == win32::Lower(std::string(b));
}

// The value of `key` in `section`, if there is one.
std::optional<std::string> ProfileValue(std::string_view text, std::string_view section,
                                        std::string_view key) {
  bool in_section = false;
  while (!text.empty()) {
    const size_t end = text.find_first_of("\r\n");
    const std::string_view line = TrimProfile(text.substr(0, end));
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    if (line.empty() || line.front() == ';') continue;
    if (line.front() == '[') {
      const size_t close = line.find(']');
      if (close == std::string_view::npos) continue;
      if (in_section) break;
      in_section = ProfileNameIs(TrimProfile(line.substr(1, close - 1)), section);
      continue;
    }
    const size_t equal = line.find('=');
    if (!in_section || equal == std::string_view::npos ||
        !ProfileNameIs(TrimProfile(line.substr(0, equal)), key))
      continue;
    std::string_view value = TrimProfile(line.substr(equal + 1));
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') &&
        value.front() == value.back())
      value = value.substr(1, value.size() - 2);
    return std::string(value);
  }
  return std::nullopt;
}

HLE64("kernel32.dll", GetPrivateProfileStringA, 6) {
  const gaddr buffer = Arg(c, 3);
  const uint32_t capacity = uint32_t(Arg(c, 4));
  if (!Arg(c, 0) || !Arg(c, 1))
    FatalF("GetPrivateProfileStringA section and key enumeration is unsupported");
  std::string path = Arg(c, 5) ? GStr(Arg(c, 5)) : "win.ini";
  if (!path.empty() && path[0] != '\\' && path[0] != '/' &&
      (path.size() < 2 || path[1] != ':'))
    path = "C:\\Windows\\" + path;

  std::string text;
  if (std::ifstream file(HostPath(path), std::ios::binary); file) {
    text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  }
  uint32_t last_error = kErrorFileNotFound;
  std::string value;
  if (const auto found =
          ProfileValue(text, GStr(Arg(c, 0)), GStr(Arg(c, 1)));
      found) {
    value = *found;
    last_error = value.size() >= capacity ? kErrorMoreData : kErrorSuccess;
  } else {
    value = GStr(Arg(c, 2));
    // Windows strips trailing ASCII spaces from the default, keeping tabs.
    value.resize(value.find_last_not_of(' ') + 1);
  }
  SetLastError(last_error);
  if (!capacity) return 0;
  if (!buffer) {
    SetLastError(kErrorInvalidParameter);
    return 0;
  }
  const size_t copied = std::min<size_t>(value.size(), capacity - 1);
  if (copied) std::memcpy(GPtr(buffer), value.data(), copied);
  *GPtr(buffer + copied) = 0;
  return uint32_t(copied);
}

// GetProfileStringA/W: the global win.ini in the guest's Windows
// directory. With no file (the usual install) the caller's default is
// returned, with ERROR_FILE_NOT_FOUND as Windows reports.
HLE64("kernel32.dll", GetProfileStringA, 5) {
  const gaddr buffer = Arg(c, 3);
  const uint32_t capacity = uint32_t(Arg(c, 4));
  if (!Arg(c, 0) || !Arg(c, 1)) return 0;  // enumeration is not a value
  std::string text;
  if (std::ifstream file(HostPath("C:\\WINDOWS\\win.ini"), std::ios::binary); file)
    text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  uint32_t last_error = kErrorFileNotFound;
  std::string value;
  if (const auto found = ProfileValue(text, GStr(Arg(c, 0)), GStr(Arg(c, 1))); found) {
    value = *found;
    last_error = value.size() >= capacity ? kErrorMoreData : kErrorSuccess;
  } else {
    value = Arg(c, 2) ? GStr(Arg(c, 2)) : "";
    value.resize(value.find_last_not_of(' ') + 1);
  }
  SetLastError(last_error);
  if (!capacity) return 0;
  if (!buffer) {
    SetLastError(kErrorInvalidParameter);
    return 0;
  }
  const size_t copied = std::min<size_t>(value.size(), capacity - 1);
  if (copied) std::memcpy(GPtr(buffer), value.data(), copied);
  *GPtr(buffer + copied) = 0;
  return uint32_t(copied);
}

HLE64("kernel32.dll", GetProfileStringW, 5) {
  const gaddr buffer = Arg(c, 3);
  const uint32_t capacity = uint32_t(Arg(c, 4));
  if (!Arg(c, 0) || !Arg(c, 1)) return 0;
  std::string text;
  if (std::ifstream file(HostPath("C:\\WINDOWS\\win.ini"), std::ios::binary); file)
    text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  uint32_t last_error = kErrorFileNotFound;
  std::string value;
  if (const auto found = ProfileValue(text, Narrow(GWStr(Arg(c, 0))),
                                      Narrow(GWStr(Arg(c, 1))));
      found) {
    value = *found;
    last_error = value.size() >= capacity ? kErrorMoreData : kErrorSuccess;
  } else {
    value = Arg(c, 2) ? Narrow(GWStr(Arg(c, 2))) : "";
    value.resize(value.find_last_not_of(' ') + 1);
  }
  SetLastError(last_error);
  if (!capacity) return 0;
  if (!buffer) {
    SetLastError(kErrorInvalidParameter);
    return 0;
  }
  const std::u16string w = Widen(value.substr(0, capacity - 1));
  for (size_t i = 0; i < w.size(); i++) Wr16(buffer + 2 * gaddr(i), w[i]);
  Wr16(buffer + 2 * gaddr(w.size()), 0);
  return uint32_t(w.size());
}

HLE64("kernel32.dll", WritePrivateProfileStringA, 4) {
  if (Arg(c, 0) || Arg(c, 1) || Arg(c, 2))
    FatalF("WritePrivateProfileStringA profile edits are unsupported");
  // The guest profile mapping cache is empty. A named refresh reports a
  // missing mapping, while a global flush succeeds.
  if (!Arg(c, 3)) return 1;
  SetLastError(kErrorFileNotFound);
  return 0;
}

HLE("kernel32.dll", SetFileAttributesA, 2) { return 1; }
HLE64("kernel32.dll", SetFileAttributesW, 2) { return 1; }

// A file that exists only in the (read-only) install cannot be deleted
// or moved away.
bool InstallOnly(const std::string& gpath) {
  return HostPath(gpath) != HostPath(gpath, PathAccess::kWrite);
}

uint32_t DeleteFile(const std::string& g) {
  if (InstallOnly(g) && Exists(HostPath(g))) {
    SetLastError(kErrorAccessDenied);
    return 0;
  }
  if (unlink(HostPath(g, PathAccess::kWrite).c_str()) != 0) {
    SetLastError(ErrnoToWin(errno));
    return 0;
  }
  return 1;
}
HLE64("kernel32.dll", DeleteFileA, 1) { return DeleteFile(GStr(Arg(c, 0))); }
HLE64("kernel32.dll", DeleteFileW, 1) { return DeleteFile(WidePath(Arg(c, 0))); }

HLE("kernel32.dll", CopyFileA, 3) {
  std::string from = HostPath(GStr(Arg(c, 0)));
  std::string to = HostPath(GStr(Arg(c, 1)), PathAccess::kWrite);
  int in = open(from.c_str(), O_RDONLY | O_CLOEXEC);
  if (in < 0) {
    SetLastError(ErrnoToWin(errno));
    return 0;
  }
  int flags = O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | (Arg(c, 2) ? O_EXCL : 0);
  int out = open(to.c_str(), flags, 0644);
  if (out < 0) {
    SetLastError(errno == EEXIST ? 80 /* ERROR_FILE_EXISTS */ : ErrnoToWin(errno));
    close(in);
    return 0;
  }
  char buf[65536];
  ssize_t n;
  bool ok = true;
  while ((n = read(in, buf, sizeof buf)) > 0)
    if (write(out, buf, size_t(n)) != n) ok = false;
  if (n < 0) ok = false;
  close(in);
  close(out);
  if (!ok) SetLastError(ErrnoToWin(errno));
  return ok ? 1 : 0;
}

uint32_t MoveFile(const std::string& gfrom, const std::string& gto, bool replace) {
  if (InstallOnly(gfrom) && Exists(HostPath(gfrom))) {
    SetLastError(kErrorAccessDenied);
    return 0;
  }
  std::string from = HostPath(gfrom, PathAccess::kWrite);
  std::string to = HostPath(gto, PathAccess::kWrite);
  struct stat st;
  if (stat(HostPath(gto).c_str(), &st) == 0 && (!replace || S_ISDIR(st.st_mode))) {
    SetLastError(replace ? kErrorAccessDenied : kErrorAlreadyExists);
    return 0;
  }
  if (rename(from.c_str(), to.c_str()) != 0) {
    SetLastError(ErrnoToWin(errno));
    return 0;
  }
  return 1;
}

HLE64("kernel32.dll", MoveFileA, 2) { return MoveFile(GStr(Arg(c, 0)), GStr(Arg(c, 1)), false); }

// MoveFileExW(from, to, flags): MOVEFILE_REPLACE_EXISTING, and
// MOVEFILE_COPY_ALLOWED / MOVEFILE_WRITE_THROUGH, which change nothing
// here (one volume; host renames are durable once they return).
HLE64("kernel32.dll", MoveFileExW, 3) {
  uint32_t flags = uint32_t(Arg(c, 2));
  if (flags & ~0xBu) FatalF("MoveFileExW: flags %X not supported", flags);
  return MoveFile(WidePath(Arg(c, 0)), WidePath(Arg(c, 1)), flags & 1);
}

uint32_t CreateDirectory(const std::string& g) {
  if (Exists(HostPath(g))) {
    SetLastError(kErrorAlreadyExists);
    return 0;
  }
  std::string path = HostPath(g, PathAccess::kWrite);
  MakeDirs(path.substr(0, path.find_last_of('/')));
  if (mkdir(path.c_str(), 0755) != 0) {
    SetLastError(errno == EEXIST ? kErrorAlreadyExists : ErrnoToWin(errno));
    return 0;
  }
  return 1;
}
HLE64("kernel32.dll", CreateDirectoryA, 2) { return CreateDirectory(GStr(Arg(c, 0))); }
HLE64("kernel32.dll", CreateDirectoryW, 2) { return CreateDirectory(WidePath(Arg(c, 0))); }

uint32_t RemoveDirectory(const std::string& g) {
  if (rmdir(HostPath(g, PathAccess::kWrite).c_str()) != 0) {
    SetLastError(ErrnoToWin(errno));
    return 0;
  }
  return 1;
}
HLE64("kernel32.dll", RemoveDirectoryA, 1) { return RemoveDirectory(GStr(Arg(c, 0))); }
HLE64("kernel32.dll", RemoveDirectoryW, 1) { return RemoveDirectory(WidePath(Arg(c, 0))); }

HLE("kernel32.dll", GetCurrentDirectoryA, 2) {
  uint32_t size = Arg(c, 0), buf = Arg(c, 1);
  std::string d = GuestCurrentDir();
  return CopyOut(buf, size, d);
}

HLE("kernel32.dll", GetCurrentDirectoryW, 2) {
  uint32_t size = Arg(c, 0), buf = Arg(c, 1);
  std::string d = GuestCurrentDir();
  if (d.size() + 1 > size) return uint32_t(d.size() + 1);
  PutWStr(buf, d);
  return uint32_t(d.size());
}

// Relative paths resolve against the new directory from then on; it must
// exist as a directory.
uint32_t SetCurrentDirectory(const std::string& path) {
  std::string g = AbsGuest(path);
  struct stat st;
  if (!Exists(HostPath(g), &st) || !S_ISDIR(st.st_mode)) {
    SetLastError(kErrorPathNotFound);
    return 0;
  }
  std::lock_guard<std::mutex> l(g_cwd_mu);
  g_cwd = g;
  return 1;
}
HLE("kernel32.dll", SetCurrentDirectoryA, 1) { return SetCurrentDirectory(GStr(Arg(c, 0))); }
HLE("kernel32.dll", SetCurrentDirectoryW, 1) { return SetCurrentDirectory(WidePath(Arg(c, 0))); }

HLE("kernel32.dll", GetFullPathNameA, 4) {
  std::string full = AbsGuest(GStr(Arg(c, 0)));
  uint32_t size = Arg(c, 1), buf = Arg(c, 2), filepart = Arg(c, 3);
  uint32_t r = CopyOut(buf, size, full);
  if (r == full.size() && filepart) {
    size_t s = full.find_last_of('\\');
    Wr32(filepart, s == std::string::npos || s + 1 == full.size()
                       ? 0
                       : buf + uint32_t(s + 1));
  }
  return r;
}

HLE("kernel32.dll", GetFullPathNameW, 4) {
  std::string full = AbsGuest(WidePath(Arg(c, 0)));
  uint32_t size = Arg(c, 1), buf = Arg(c, 2), filepart = Arg(c, 3);
  if (full.size() + 1 > size) return uint32_t(full.size() + 1);
  PutWStr(buf, full);
  if (filepart) {
    size_t s = full.find_last_of('\\');
    Wr32(filepart, s == std::string::npos || s + 1 == full.size()
                       ? 0
                       : buf + uint32_t((s + 1) * 2));
  }
  return uint32_t(full.size());
}

HLE("kernel32.dll", GetLongPathNameA, 3) {
  std::string full = GStr(Arg(c, 0));
  uint32_t buf = Arg(c, 1), size = Arg(c, 2);
  return CopyOut(buf, size, full);
}

HLE("kernel32.dll", GetTempPathA, 2) {
  std::string t = "C:\\TEMP\\";
  MakeDirs(UserDataRoot() + "/TEMP");
  return CopyOut(Arg(c, 1), Arg(c, 0), t);
}

HLE("kernel32.dll", GetTempFileNameA, 4) {
  static uint32_t counter = 1;
  std::string dir = GStr(Arg(c, 0)), prefix = GStr(Arg(c, 1)).substr(0, 3);
  uint32_t unique = Arg(c, 2) ? Arg(c, 2) : counter++;
  char name[32];
  std::snprintf(name, sizeof name, "%s%X.TMP", prefix.c_str(), unique & 0xFFFF);
  std::string full = dir;
  if (!full.empty() && full.back() != '\\') full += '\\';
  full += name;
  PutStr(Arg(c, 3), full);
  if (!Arg(c, 2)) {
    int fd = open(HostPath(full, PathAccess::kWrite).c_str(),
                  O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    if (fd >= 0) close(fd);
  }
  return unique;
}

// ---- find ------------------------------------------------------------------

// WIN32_FIND_DATAA (320 bytes) or, `wide`, WIN32_FIND_DATAW (592 bytes):
// the same fields up to cFileName at +44.
void FillFindData(uint32_t fd, const std::string& host_dir, const std::string& name,
                  bool wide = false) {
  struct stat st{};
  stat((host_dir + "/" + name).c_str(), &st);
  std::memset(GPtr(fd), 0, wide ? 592 : 320);
  Wr32(fd + 0, AttributesOf(st, name));
  PutFileTime(fd + 4, platform::StatModifyTime(st));   // creation
  PutFileTime(fd + 12, platform::StatAccessTime(st));  // access
  PutFileTime(fd + 20, platform::StatModifyTime(st));  // write
  Wr32(fd + 28, uint32_t(uint64_t(st.st_size) >> 32));
  Wr32(fd + 32, uint32_t(st.st_size));
  if (wide) {  // cFileName; the block is zeroed, so it stays NUL-terminated
    const std::u16string w = win32::Widen(name.substr(0, 259));
    for (size_t i = 0; i < w.size(); i++) Wr16(fd + 44 + 2 * uint32_t(i), w[i]);
  } else {
    PutStr(fd + 44, name.substr(0, 259));
  }
  // cAlternateFileName (8.3) left empty.
}

uint32_t FindFirstFile(Ctx& c, const std::string& guest_pattern, bool wide) {
  std::string pattern = AbsGuest(guest_pattern);
  size_t s = pattern.find_last_of('\\');
  std::string gdir = pattern.substr(0, s), mask = pattern.substr(s + 1);
  if (gdir.size() == 2) gdir += '\\';
  auto f = std::make_shared<FindObject>();
  std::set<std::string> seen;  // lower case: the overlay hides the install
  for (const std::string& hdir : HostDirs(gdir)) {
    std::vector<std::string> names;
    if (!ListHostDir(hdir, &names)) continue;
    for (const std::string& name : names) {
      std::string ln = Lower(name);
      if (MatchFileMask(mask, name) && seen.insert(ln).second)
        f->entries.push_back({hdir, name});
    }
  }
  if (f->entries.empty()) {
    SetLastError(kErrorFileNotFound);
    return kInvalidHandle;
  }
  FillFindData(Arg(c, 1), f->entries[0].first, f->entries[0].second, wide);
  f->next = 1;
  return NewHandle(f);
}
HLE("kernel32.dll", FindFirstFileA, 2) { return FindFirstFile(c, GStr(Arg(c, 0)), false); }
HLE("kernel32.dll", FindFirstFileW, 2) { return FindFirstFile(c, WidePath(Arg(c, 0)), true); }

uint32_t FindNextFile(Ctx& c, bool wide) {
  auto o = GetHandle(Arg(c, 0));
  if (!o || o->type != KObject::Type::Find) {
    SetLastError(kErrorInvalidHandle);
    return 0;
  }
  auto* f = static_cast<FindObject*>(o.get());
  if (f->next >= f->entries.size()) {
    SetLastError(kErrorNoMoreFiles);
    return 0;
  }
  const auto& [hdir, name] = f->entries[f->next++];
  FillFindData(Arg(c, 1), hdir, name, wide);
  return 1;
}
HLE("kernel32.dll", FindNextFileA, 2) { return FindNextFile(c, false); }
HLE("kernel32.dll", FindNextFileW, 2) { return FindNextFile(c, true); }

HLE("kernel32.dll", FindClose, 1) {
  return CloseHandleValue(Arg(c, 0)) ? 1 : 0;
}

// ---- volumes -----------------------------------------------------------------

HLE("kernel32.dll", GetDriveTypeA, 1) { return 3; }  // DRIVE_FIXED

HLE("kernel32.dll", GetLogicalDriveStringsA, 2) {
  const char s[] = "C:\\\0";  // double-NUL terminated list
  if (Arg(c, 0) < sizeof s) return sizeof s;
  std::memcpy(GPtr(Arg(c, 1)), s, sizeof s);
  return sizeof s - 1;
}

HLE("kernel32.dll", GetVolumeInformationA, 8) {
  if (Arg(c, 1) && Arg(c, 2)) PutStr(Arg(c, 1), win32::Upper(Game().id));
  if (Arg(c, 3)) Wr32(Arg(c, 3), kVolumeSerial);
  if (Arg(c, 4)) Wr32(Arg(c, 4), 255);
  if (Arg(c, 5)) Wr32(Arg(c, 5), 0x700FF);
  if (Arg(c, 6) && Arg(c, 7)) PutStr(Arg(c, 6), "NTFS");
  return 1;
}

HLE("kernel32.dll", GetDiskFreeSpaceExA, 4) {
  // 8 GiB free of 64 GiB, reported in 64-bit ULARGE_INTEGERs.
  if (Arg(c, 1)) Wr64(Arg(c, 1), 8ull << 30);
  if (Arg(c, 2)) Wr64(Arg(c, 2), 64ull << 30);
  if (Arg(c, 3)) Wr64(Arg(c, 3), 8ull << 30);
  return 1;
}

}  // namespace
}  // namespace hle
}  // namespace recomp
