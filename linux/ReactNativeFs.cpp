// ReactNativeFs for Linux: the native half of @dr.pogodin/react-native-fs. The method names,
// argument order and result shapes are the package's codegen spec (src/NativeReactNativeFs.ts);
// file contents cross as base64, as on the other platforms.
//
// Paths are the system's own: JavaScript gives and receives /home/me/file. A file:// URI is
// accepted wherever a path is. Errors carry Node's codes (ENOENT, EISDIR, EACCES…), which is
// what the package reports on every platform.
#include "ReactNativeFsLinux.h"

#include <api/Http.h>
#include <api/NativeModule.h>
#include <api/Paths.h>

#include <glib.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <unordered_map>

namespace fs = std::filesystem;

namespace rnfs {

namespace {

using layla::ModuleError;
using layla::toNativePath;

[[noreturn]] void fail(const char *code, const std::string &what, const std::string &path) {
  throw ModuleError{code, std::string(code) + ": " + what + ", '" + path + "'"};
}

[[noreturn]] void failWith(int error, const std::string &operation, const std::string &path) {
  switch (error) {
    case ENOENT:
      fail("ENOENT", "no such file or directory, " + operation, path);
    case EACCES:
    case EPERM:
      fail("EACCES", "permission denied, " + operation, path);
    case EISDIR:
      fail("EISDIR", "illegal operation on a directory, " + operation, path);
    case ENOTDIR:
      fail("ENOTDIR", "not a directory, " + operation, path);
    case EEXIST:
      fail("EEXIST", "file already exists, " + operation, path);
    case ENOSPC:
      fail("ENOSPC", "no space left on device, " + operation, path);
    default:
      fail("EUNSPECIFIED", std::string(std::strerror(error)) + ", " + operation, path);
  }
}

[[noreturn]] void failFromErrno(const std::string &operation, const std::string &path) {
  failWith(errno, operation, path);
}

void check(const std::error_code &error, const std::string &operation, const std::string &path) {
  if (error) {
    failWith(error.value(), operation, path);
  }
}

std::string text(const folly::dynamic &arguments, size_t index) {
  if (index >= arguments.size() || !arguments[index].isString()) {
    throw ModuleError{"EINVAL", "A path argument is missing"};
  }
  return arguments[index].getString();
}

/** An optional whole number argument. */
long long number(const folly::dynamic &arguments, size_t index, long long fallback) {
  return index < arguments.size() && arguments[index].isNumber() ? arguments[index].asInt() : fallback;
}

std::string readAll(const std::string &given) {
  auto path = toNativePath(given);
  std::error_code error;
  if (fs::is_directory(path, error)) {
    fail("EISDIR", "illegal operation on a directory, read", given);
  }
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    failFromErrno("open", given);
  }
  return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

/** Writes `bytes` at `position`, or at the end when it is negative. `mode` applies without a position. */
void writeAt(const std::string &given, const std::string &bytes, std::ios::openmode mode, long long position = -1) {
  auto path = toNativePath(given);
  std::fstream file;
  if (position >= 0) {
    // Writing at an offset keeps the rest of the file, and creates the file when there is none.
    file.open(path, std::ios::binary | std::ios::in | std::ios::out);
    if (!file) {
      file.open(path, std::ios::binary | std::ios::out);
    }
  } else {
    file.open(path, std::ios::binary | std::ios::out | mode);
  }
  if (!file) {
    failFromErrno("open", given);
  }
  if (position >= 0) {
    file.seekp(position);
  }
  file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  file.flush();
  if (!file) {
    failFromErrno("write", given);
  }
}

double seconds(const timespec &time) {
  return static_cast<double>(time.tv_sec) + static_cast<double>(time.tv_nsec) / 1e9;
}

/**
 * What stat and readDir report about one entry. Times are seconds with a fraction; the package's
 * JavaScript multiplies by 1000. stat(2) has no creation time, so the status-change time stands
 * in, as it does in Node.
 */
folly::dynamic describe(const struct stat &info) {
  bool directory = S_ISDIR(info.st_mode);
  return folly::dynamic::object("ctime", seconds(info.st_ctim))("mtime", seconds(info.st_mtim))(
      "size", directory ? 0.0 : static_cast<double>(info.st_size))("type", directory ? "1" : "0")(
      "mode", static_cast<double>(info.st_mode & 0777));
}

std::string userDirectory(GUserDirectory directory, const char *fallback) {
  const auto *path = g_get_user_special_dir(directory);
  return path != nullptr ? std::string(path) : std::string(g_get_home_dir()) + "/" + fallback;
}

void copyTree(const std::string &from, const std::string &into, const char *operation) {
  std::error_code error;
  fs::copy(
      toNativePath(from),
      toNativePath(into),
      fs::copy_options::recursive | fs::copy_options::overwrite_existing,
      error);
  check(error, operation, from);
}

std::string hashFile(const std::string &given, const std::string &algorithm) {
  static const std::unordered_map<std::string, GChecksumType> kinds{
      {"md5", G_CHECKSUM_MD5},       {"sha1", G_CHECKSUM_SHA1},     {"sha256", G_CHECKSUM_SHA256},
      {"sha384", G_CHECKSUM_SHA384}, {"sha512", G_CHECKSUM_SHA512},
  };
  auto kind = kinds.find(algorithm);
  if (kind == kinds.end()) {
    throw ModuleError{"EINVAL", "Invalid hash algorithm: " + algorithm};
  }
  auto path = toNativePath(given);
  std::error_code error;
  if (fs::is_directory(path, error)) {
    fail("EISDIR", "illegal operation on a directory, read", given);
  }
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    failFromErrno("open", given);
  }
  auto *checksum = g_checksum_new(kind->second);
  char buffer[1 << 16];
  while (file.read(buffer, sizeof(buffer)) || file.gcount() > 0) {
    g_checksum_update(checksum, reinterpret_cast<const guchar *>(buffer), static_cast<gssize>(file.gcount()));
  }
  std::string hex = g_checksum_get_string(checksum);
  g_checksum_free(checksum);
  return hex;
}

class ReactNativeFs final : public layla::NativeModule {
 public:
  explicit ReactNativeFs(std::shared_ptr<facebook::react::CallInvoker> jsInvoker)
      : NativeModule(kModuleName, std::move(jsInvoker)) {
    syncMethod("getConstants", [](const folly::dynamic &) {
      const auto &directories = layla::appDirectories();
      auto documents = userDirectory(G_USER_DIRECTORY_DOCUMENTS, "Documents");
      return folly::dynamic::object("MainBundlePath", directories.bundle)(
          "CachesDirectoryPath", directories.localCache)("DocumentDirectoryPath", directories.localState)(
          "TemporaryDirectoryPath", directories.temporary)("RoamingDirectoryPath", directories.roaming)(
          "LibraryDirectoryPath", directories.localState)(
          "DownloadDirectoryPath", userDirectory(G_USER_DIRECTORY_DOWNLOAD, "Downloads"))(
          "ExternalDirectoryPath", documents)("ExternalStorageDirectoryPath", documents)(
          "ExternalCachesDirectoryPath", directories.localCache)(
          "PicturesDirectoryPath", userDirectory(G_USER_DIRECTORY_PICTURES, "Pictures"))(
          // The values the package's JavaScript compares `type` against.
          "FileTypeRegular", "0")("FileTypeDirectory", "1")("DocumentDirectory", 0);
    });

    asyncMethod("exists", [](const folly::dynamic &arguments) -> folly::dynamic {
      std::error_code error;
      return fs::exists(toNativePath(text(arguments, 0)), error);
    });

    asyncMethod("mkdir", [](const folly::dynamic &arguments) -> folly::dynamic {
      auto given = text(arguments, 0);
      std::error_code error;
      fs::create_directories(toNativePath(given), error);
      check(error, "mkdir", given);
      return nullptr;
    });

    asyncMethod("readFile", [](const folly::dynamic &arguments) -> folly::dynamic {
      auto bytes = readAll(text(arguments, 0));
      return layla::base64Encode(bytes.data(), bytes.size());
    });

    asyncMethod("read", [](const folly::dynamic &arguments) -> folly::dynamic {
      auto given = text(arguments, 0);
      auto length = number(arguments, 1, 0);
      auto position = std::max<long long>(number(arguments, 2, 0), 0);
      auto path = toNativePath(given);
      std::error_code error;
      if (fs::is_directory(path, error)) {
        fail("EISDIR", "illegal operation on a directory, read", given);
      }
      std::ifstream file(path, std::ios::binary);
      if (!file) {
        failFromErrno("open", given);
      }
      file.seekg(position);
      std::string bytes;
      if (length > 0) {
        bytes.resize(static_cast<size_t>(length));
        file.read(bytes.data(), length);
        bytes.resize(static_cast<size_t>(file.gcount()));
      } else {
        bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
      }
      return layla::base64Encode(bytes.data(), bytes.size());
    });

    asyncMethod("writeFile", [](const folly::dynamic &arguments) -> folly::dynamic {
      writeAt(text(arguments, 0), layla::base64Decode(text(arguments, 1)), std::ios::trunc);
      return nullptr;
    });

    asyncMethod("appendFile", [](const folly::dynamic &arguments) -> folly::dynamic {
      writeAt(text(arguments, 0), layla::base64Decode(text(arguments, 1)), std::ios::app);
      return nullptr;
    });

    asyncMethod("write", [](const folly::dynamic &arguments) -> folly::dynamic {
      // A negative position appends.
      writeAt(text(arguments, 0), layla::base64Decode(text(arguments, 1)), std::ios::app, number(arguments, 2, -1));
      return nullptr;
    });

    asyncMethod("readDir", [](const folly::dynamic &arguments) -> folly::dynamic {
      auto given = text(arguments, 0);
      std::error_code error;
      fs::directory_iterator entries(toNativePath(given), error);
      check(error, "scandir", given);
      folly::dynamic result = folly::dynamic::array();
      for (const auto &entry : entries) {
        struct stat info {};
        if (::stat(entry.path().c_str(), &info) != 0) {
          continue; // a dangling link, or removed while listing
        }
        auto item = describe(info);
        item["name"] = entry.path().filename().string();
        item["path"] = entry.path().string();
        result.push_back(std::move(item));
      }
      return result;
    });

    asyncMethod("stat", [](const folly::dynamic &arguments) -> folly::dynamic {
      auto given = text(arguments, 0);
      struct stat info {};
      if (::stat(toNativePath(given).c_str(), &info) != 0) {
        failFromErrno("stat", given);
      }
      auto result = describe(info);
      result["originalFilepath"] = given;
      return result;
    });

    // Removes a file, or a directory with everything in it.
    asyncMethod("unlink", [](const folly::dynamic &arguments) -> folly::dynamic {
      auto given = text(arguments, 0);
      auto path = toNativePath(given);
      std::error_code error;
      if (!fs::exists(fs::symlink_status(path, error))) {
        fail("ENOENT", "no such file or directory, unlink", given);
      }
      if (path == "/" || path == g_get_home_dir()) {
        fail("EACCES", "refusing to remove a whole volume or the home directory, unlink", given);
      }
      fs::remove_all(path, error);
      check(error, "unlink", given);
      return nullptr;
    });

    asyncMethod("moveFile", [](const folly::dynamic &arguments) -> folly::dynamic {
      auto from = text(arguments, 0);
      auto source = toNativePath(from);
      auto target = toNativePath(text(arguments, 1));
      std::error_code error;
      fs::rename(source, target, error);
      if (error == std::errc::cross_device_link) {
        // rename cannot cross file systems: copy, then remove the source.
        error.clear();
        fs::copy(source, target, fs::copy_options::recursive | fs::copy_options::overwrite_existing, error);
        if (!error) {
          fs::remove_all(source, error);
        }
      }
      check(error, "rename", from);
      return nullptr;
    });

    asyncMethod("copyFile", [](const folly::dynamic &arguments) -> folly::dynamic {
      copyTree(text(arguments, 0), text(arguments, 1), "copyfile");
      return nullptr;
    });
    asyncMethod("copyFolder", [](const folly::dynamic &arguments) -> folly::dynamic {
      copyTree(text(arguments, 0), text(arguments, 1), "copyfolder");
      return nullptr;
    });

    // Sets the modification time (milliseconds from JavaScript). A creation time cannot be set on
    // Linux, so `ctime` is accepted and ignored.
    asyncMethod("touch", [](const folly::dynamic &arguments) -> folly::dynamic {
      auto given = text(arguments, 0);
      timespec times[2] = {{0, UTIME_OMIT}, {0, UTIME_NOW}};
      if (arguments.size() > 1 && arguments[1].isObject()) {
        if (const auto *mtime = arguments[1].get_ptr("mtime"); mtime != nullptr && mtime->isNumber()) {
          auto milliseconds = mtime->asDouble();
          times[1].tv_sec = static_cast<time_t>(std::floor(milliseconds / 1000));
          times[1].tv_nsec = static_cast<long>(std::fmod(milliseconds, 1000) * 1e6);
        }
      }
      if (::utimensat(AT_FDCWD, toNativePath(given).c_str(), times, 0) != 0) {
        failFromErrno("utime", given);
      }
      return nullptr;
    });

    asyncMethod("hash", [](const folly::dynamic &arguments) -> folly::dynamic {
      return hashFile(text(arguments, 0), text(arguments, 1));
    });

    asyncMethod("getFSInfo", [](const folly::dynamic &) -> folly::dynamic {
      struct statvfs info {};
      if (::statvfs(layla::appDirectories().localState.c_str(), &info) != 0) {
        throw ModuleError{"EUNSPECIFIED", std::strerror(errno)};
      }
      auto total = static_cast<double>(info.f_blocks) * static_cast<double>(info.f_frsize);
      auto free = static_cast<double>(info.f_bavail) * static_cast<double>(info.f_frsize);
      return folly::dynamic::object("totalSpace", total)("totalSpaceEx", total)("freeSpace", free)("freeSpaceEx", free);
    });

    // Android's asset and resource stores, and its media scanner: there is nothing of the kind here.
    for (const char *name : {"existsAssets", "existsRes"}) {
      asyncMethod(name, [](const folly::dynamic &) -> folly::dynamic { return false; });
    }
    asyncMethod("scanFile", [](const folly::dynamic &) -> folly::dynamic { return nullptr; });
    asyncMethod("getAllExternalFilesDirs", [](const folly::dynamic &) -> folly::dynamic {
      return folly::dynamic::array();
    });

    for (const char *name :
         {"onDownloadBegin", "onDownloadProgress", "onDownloadResumable", "onUploadBegin", "onUploadProgress"}) {
      eventEmitter(name);
    }

    // Each download runs on a thread of its own, so file operations are not queued behind it.
    detachedMethod("downloadFile", [this, jobs = jobs_](const folly::dynamic &arguments) -> folly::dynamic {
      auto options = arguments.empty() ? folly::dynamic(folly::dynamic::object()) : arguments[0];
      if (!options.isObject()) {
        throw ModuleError{"EINVAL", "downloadFile: options are missing"};
      }
      auto option = [&](const char *key) {
        const auto *value = options.get_ptr(key);
        return value != nullptr && value->isString() ? value->getString() : std::string();
      };
      auto count = [&](const char *key) {
        const auto *value = options.get_ptr(key);
        return value != nullptr && value->isNumber() ? value->asInt() : 0;
      };
      auto jobId = count("jobId");
      auto url = option("fromUrl");
      auto path = toNativePath(option("toFile"));

      layla::http::Request request;
      request.url = url;
      if (const auto *headers = options.get_ptr("headers"); headers != nullptr && headers->isObject()) {
        for (const auto &[name, value] : headers->items()) {
          request.headers.emplace_back(name.asString(), value.asString());
        }
      }

      struct State {
        std::ofstream file;
        int64_t written = 0;
        int64_t contentLength = -1;
        long status = 0;
        bool writeFailed = false;
        std::chrono::steady_clock::time_point lastProgress{};
        std::promise<std::string> done;
      };
      auto state = std::make_shared<State>();
      // The least time between two progress events, so a fast transfer does not flood JavaScript.
      auto interval = std::chrono::milliseconds(std::max<int64_t>(count("progressInterval"), 50));

      layla::http::Callbacks callbacks;
      callbacks.onResponse = [this, state, path, jobId](const layla::http::Response &response) {
        state->status = response.status;
        state->contentLength = response.contentLength;
        state->file.open(path, std::ios::binary | std::ios::trunc);
        state->writeFailed = !state->file;
        folly::dynamic headers = folly::dynamic::object();
        for (const auto &[name, value] : response.headers) {
          headers[name] = value;
        }
        emitEvent(
            "onDownloadBegin",
            folly::dynamic::object("jobId", jobId)("statusCode", response.status)(
                "contentLength", response.contentLength)("headers", std::move(headers)));
      };
      callbacks.onData = [this, state, jobId, interval](const char *data, size_t size) {
        state->file.write(data, static_cast<std::streamsize>(size));
        state->writeFailed = state->writeFailed || !state->file;
        state->written += static_cast<int64_t>(size);
        auto now = std::chrono::steady_clock::now();
        if (now - state->lastProgress >= interval || state->written == state->contentLength) {
          state->lastProgress = now;
          emitEvent(
              "onDownloadProgress",
              folly::dynamic::object("jobId", jobId)("contentLength", state->contentLength)(
                  "bytesWritten", state->written));
        }
      };
      callbacks.onComplete = [state](const std::string &error, bool, long) { state->done.set_value(error); };

      auto finished = state->done.get_future();
      {
        std::lock_guard lock(jobs->mutex);
        jobs->handles[jobId] = layla::http::start(std::move(request), std::move(callbacks));
      }
      auto error = finished.get();
      state->file.close();
      {
        std::lock_guard lock(jobs->mutex);
        jobs->handles.erase(jobId);
      }
      jobs->idle.notify_all();
      if (error.empty() && state->writeFailed) {
        error = "cannot write " + path;
      }
      if (!error.empty()) {
        std::error_code ignored;
        fs::remove(path, ignored);
        throw ModuleError{"EUNSPECIFIED", "Download of " + url + " failed: " + error};
      }
      return folly::dynamic::object("jobId", jobId)("statusCode", state->status)("bytesWritten", state->written);
    });

    syncMethod("stopDownload", [jobs = jobs_](const folly::dynamic &arguments) -> folly::dynamic {
      std::lock_guard lock(jobs->mutex);
      if (auto found = jobs->handles.find(number(arguments, 0, -1)); found != jobs->handles.end()) {
        found->second->cancel();
      }
      return nullptr;
    });

    // Not implemented yet. They reject, so a caller sees an error instead of waiting for ever.
    // Layla picks files through its file-pickers module, not through this one.
    for (const char *name : {"uploadFiles", "pickFile"}) {
      asyncMethod(name, [name = std::string(name)](const folly::dynamic &) -> folly::dynamic {
        throw ModuleError{"ERR_UNSUPPORTED", "ReactNativeFs." + name + " is not implemented on Linux"};
      });
    }
    for (const char *name : {"stopUpload", "resumeDownload", "completeHandlerIOS"}) {
      syncMethod(name, [](const folly::dynamic &) -> folly::dynamic { return nullptr; });
    }
  }

  ~ReactNativeFs() override {
    // A download's thread emits events through this object: stop them all and wait for the last
    // event before it goes away.
    {
      std::unique_lock lock(jobs_->mutex);
      for (auto &[jobId, handle] : jobs_->handles) {
        handle->cancel();
      }
      jobs_->idle.wait(lock, [this] { return jobs_->handles.empty(); });
    }
    finishPendingWork();
  }

 private:
  struct Jobs {
    std::mutex mutex;
    std::condition_variable idle;
    std::unordered_map<int64_t, std::shared_ptr<layla::http::Handle>> handles;
  };
  std::shared_ptr<Jobs> jobs_ = std::make_shared<Jobs>();
};

} // namespace

std::shared_ptr<facebook::react::TurboModule> makeReactNativeFsModule(
    const std::shared_ptr<facebook::react::CallInvoker> &jsInvoker) {
  return std::make_shared<ReactNativeFs>(jsInvoker);
}

} // namespace rnfs
