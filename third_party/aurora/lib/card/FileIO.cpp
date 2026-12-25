#include "FileIO.hpp"

#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_filesystem.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "../fs_helper.hpp"
#include "../internal.hpp"

namespace aurora::card {
namespace {
Module Log("aurora::card");
bool replaceFileAtomically(const std::string& path, const uint8_t* data, size_t size);

// mp6: card files live in memory once touched, and saves reach the disk from
// one background writer thread. The game saves on its own thread (results
// screens), and opening, flushing and renaming a file there cost 18-31 ms a
// save. Reads are served from memory, so they always see the latest write.
// The writer takes a copy of a file's newest contents and replaces the file
// atomically, as before, so the disk only ever holds a complete version the
// game wrote, never an older one after a newer (versions written in quick
// succession may be skipped); a crash loses at most the writes of the last
// few milliseconds. Writes that fail are retried every second, and exit
// waits for the writer (the destructor of g_files).
struct CardFiles {
  struct Image {
    std::vector<uint8_t> data;
    bool dirty = false;
    bool failed = false; // its last background write failed (fileWrite then reports an error)
  };
  std::mutex mutex;
  std::condition_variable wake; // the game wrote something, or exit
  std::condition_variable idle; // the writer caught up, or a write failed
  std::unordered_map<std::string, Image> images;
  std::thread writer;
  bool writing = false;
  bool failed = false;
  bool stop = false;

  Image* find(const std::string& path) {
    const auto it = images.find(path);
    return it == images.end() ? nullptr : &it->second;
  }

  bool anyDirty() const {
    for (const auto& [path, image] : images) {
      if (image.dirty) {
        return true;
      }
    }
    return false;
  }

  // The file's contents, read whole from disk the first time. Caller holds mutex.
  Image* load(const std::string& path) {
    if (Image* image = find(path)) {
      return image;
    }
    SDL_IOStream* stream = FileIO::fileOpen(path, "rb");
    if (stream == nullptr) {
      return nullptr;
    }
    const Sint64 size = SDL_GetIOSize(stream);
    std::vector<uint8_t> data(size > 0 ? static_cast<size_t>(size) : 0);
    size_t total = 0;
    while (total < data.size()) {
      const size_t read = SDL_ReadIO(stream, data.data() + total, data.size() - total);
      if (read == 0) {
        break;
      }
      total += read;
    }
    SDL_CloseIO(stream);
    if (size < 0 || total != data.size()) {
      return nullptr;
    }
    return &(images[path] = Image{std::move(data), false});
  }

  void changed(std::unique_lock<std::mutex>& lock) {
#ifndef __EMSCRIPTEN__
    if (!stop) {
      if (!writer.joinable()) {
        writer = std::thread([this] { run(); });
      }
      wake.notify_one();
      return;
    }
#endif
    // No threads on the web, and none to start once exit has begun (a new
    // thread inside the destructor would terminate): write now (a failed
    // file stays dirty for the next write).
    while (anyDirty() && writeOne(lock)) {
    }
  }

  // Writes one dirty file. Caller holds lock; it is released during the write.
  bool writeOne(std::unique_lock<std::mutex>& lock) {
    // Never two writes at once: they share one .tmp name.
    while (writing) {
      idle.wait(lock);
    }
    for (auto& [path, image] : images) {
      if (!image.dirty) {
        continue;
      }
      const std::string name = path;
      const std::vector<uint8_t> data = image.data;
      image.dirty = false;
      writing = true;
      lock.unlock();
      const bool ok = replaceFileAtomically(name, data.data(), data.size());
      lock.lock();
      writing = false;
      idle.notify_all();
      if (!ok) {
        Log.error("Failed to write card file '{}'; trying again", name);
      }
      if (Image* again = find(name)) {
        again->failed = !ok;
        again->dirty = again->dirty || !ok;
      }
      failed = !ok;
      return ok;
    }
    return false;
  }

  void run() {
    std::unique_lock lock(mutex);
    for (;;) {
      if (anyDirty()) {
        if (writeOne(lock)) {
          continue;
        }
        idle.notify_all(); // a waiting flush gives up on a failed write
        if (stop) {
          return; // exit: one last try failed
        }
        wake.wait_for(lock, std::chrono::seconds(1));
        continue;
      }
      idle.notify_all();
      if (stop) {
        return;
      }
      wake.wait(lock);
    }
  }

  // Returns once everything written so far is on disk (or a write failed).
  void flush(std::unique_lock<std::mutex>& lock) {
    idle.wait(lock, [this] { return !writing && (!anyDirty() || failed); });
  }

  // Pushes pending writes to disk now (bounded: a failing file is not waited on for ever).
  void flushAll() {
    std::unique_lock lock(mutex);
    if (writer.joinable()) {
      wake.notify_one();
    }
    idle.wait_for(lock, std::chrono::seconds(2), [this] { return !writing && !anyDirty(); });
  }

  ~CardFiles() {
    {
      std::lock_guard lock(mutex);
      stop = true;
    }
    wake.notify_one();
    if (writer.joinable()) {
      writer.join();
    }
  }
};

CardFiles g_files;
} // namespace

FileIO::FileIO(const std::filesystem::path& filename, bool truncate) {
  m_path = fs_path_to_string(filename);;

  if (truncate) {
    // Created (or emptied) by the first write -- see m_truncatePending.
    m_ready = !m_path.empty();
    m_truncatePending = true;
    return;
  }
  // mp6: no open-and-flush probe on every card access (it was most of a
  // save's cost); a file already in memory exists, else ask the file system.
  if (m_path.empty()) {
    return;
  }
  std::lock_guard lock(g_files.mutex);
  SDL_PathInfo info;
  m_ready = g_files.find(m_path) != nullptr ||
            (SDL_GetPathInfo(m_path.c_str(), &info) && info.type == SDL_PATHTYPE_FILE);
}

FileIO::FileIO(FileIO&& other) noexcept {
  m_path = std::move(other.m_path);
  m_ready = std::exchange(other.m_ready, false);
  m_truncatePending = std::exchange(other.m_truncatePending, false);
}

FileIO& FileIO::operator=(FileIO&& other) noexcept {
  if (this != &other) {
    m_path = std::move(other.m_path);
    m_ready = std::exchange(other.m_ready, false);
    m_truncatePending = std::exchange(other.m_truncatePending, false);
  }
  return *this;
}

bool FileIO::fileRead(void* buf, size_t length, off_t offset) {
  if (!isReady() || m_truncatePending || offset < 0) {
    return false;
  }
  std::lock_guard lock(g_files.mutex);
  const CardFiles::Image* image = g_files.load(m_path);
  if (image == nullptr || static_cast<size_t>(offset) > image->data.size() ||
      length > image->data.size() - static_cast<size_t>(offset)) {
    return false;
  }
  if (length != 0) {
    std::memcpy(buf, image->data.data() + offset, length);
  }
  return true;
}

// mp6: a save write replaces the whole file atomically. Writing in place
// (open, seek, write, close) left a torn .gci whenever the process died
// mid-write -- Android kills a backgrounded app without warning, and power
// can go at any time -- and the game then refuses the save. The file is
// small (MP6's save is 40 KB), so each write applies the change to the file's
// image in memory, and the writer thread (CardFiles above) writes the result
// to <name>.tmp, makes it durable, and renames it over the original: a reader
// only ever sees the old file or the new one.
namespace {

#ifdef _WIN32
bool widen(const std::string& utf8, std::wstring& out) {
  const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(), -1, nullptr, 0);
  if (n <= 0) {
    return false;
  }
  out.resize(static_cast<size_t>(n));
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(), -1, out.data(), n) == n;
}

bool replaceFileAtomically(const std::string& path, const uint8_t* data, size_t size) {
  std::wstring wpath, wtmp;
  if (!widen(path, wpath) || !widen(path + ".tmp", wtmp)) {
    return false;
  }
  HANDLE h = CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  size_t done = 0;
  bool ok = true;
  while (ok && done < size) {
    DWORD chunk = static_cast<DWORD>(size - done > 0x40000000u ? 0x40000000u : size - done);
    DWORD written = 0;
    ok = WriteFile(h, data + done, chunk, &written, nullptr) && written == chunk;
    done += written;
  }
  ok = ok && FlushFileBuffers(h);
  CloseHandle(h);
  // MOVEFILE_REPLACE_EXISTING replaces the old save in one step;
  // WRITE_THROUGH returns only once the rename is on disk.
  if (!ok || !MoveFileExW(wtmp.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(wtmp.c_str());
    return false;
  }
  return true;
}
#else
bool replaceFileAtomically(const std::string& path, const uint8_t* data, size_t size) {
  const std::string tmp = path + ".tmp";
  int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    return false;
  }
  size_t done = 0;
  bool ok = true;
  while (ok && done < size) {
    const ssize_t n = write(fd, data + done, size - done);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    ok = n > 0;
    if (ok) {
      done += static_cast<size_t>(n);
    }
  }
  // fsync before the rename, so a crash cannot leave the new name pointing at
  // unwritten data. (The web build's in-memory and IndexedDB file systems
  // accept fsync as a no-op; IndexedDB persists on the page's next sync.)
  ok = ok && fsync(fd) == 0;
  ok = close(fd) == 0 && ok;
  if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  // And the directory, so the rename itself survives a power loss.
  const size_t slash = path.find_last_of('/');
  const std::string dir = slash == std::string::npos ? std::string(".") : path.substr(0, slash);
  const int dfd = open(dir.c_str(), O_RDONLY | O_CLOEXEC);
  if (dfd >= 0) {
    fsync(dfd);
    close(dfd);
  }
  return true;
}
#endif

} // namespace

bool FileIO::fileWrite(const void* buf, size_t length, off_t offset) {
  if (!isReady() || offset < 0) {
    return false;
  }
  std::unique_lock lock(g_files.mutex);
  CardFiles::Image* image = nullptr;
  if (m_truncatePending) {
    const CardFiles::Image* old = g_files.find(m_path);
    const bool failed = old != nullptr && old->failed;
    image = &(g_files.images[m_path] = {});
    image->failed = failed;
  } else {
    image = g_files.load(m_path);
  }
  if (image == nullptr) {
    return false;
  }
  std::vector<uint8_t>& contents = image->data;
  const size_t end = static_cast<size_t>(offset) + length;
  if (contents.size() < end) {
    contents.resize(end);
  }
  if (length != 0) {
    std::memcpy(contents.data() + offset, buf, length);
  }
  image->dirty = true;
  g_files.changed(lock);
  m_truncatePending = false;
  // The copy is kept and retried, but the game is told while the disk refuses it.
  return !image->failed;
}

size_t FileIO::fileSize() const {
  if (m_truncatePending) {
    return 0;
  }
  std::lock_guard lock(g_files.mutex);
  const CardFiles::Image* image = g_files.load(m_path);
  return image != nullptr ? image->data.size() : 0;
}

bool FileIO::deleteFile() {
  // The writer must not put the file back after it is gone.
  std::unique_lock lock(g_files.mutex);
  g_files.flush(lock);
  g_files.images.erase(m_path);
  if (SDL_RemovePath(m_path.c_str())) {
    m_ready = false;
    m_path.clear();
    return true;
  }
  return false;
}

FileIO::operator bool() const { return isReady(); }

void flushAll() { g_files.flushAll(); }

} // namespace aurora::card

// For the C side (savestate.c's _exit skips the destructor that waits for the writer).
extern "C" void aurora_card_flush(void) { aurora::card::flushAll(); }
