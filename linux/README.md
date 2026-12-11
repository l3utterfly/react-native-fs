# ReactNativeFs for Linux

The Linux half of this package, for Layla's Linux desktop app. There is no React Native for Linux
to autolink against: the module is a static library that Layla's own host builds and registers
(`linux/CMakeLists.txt` and `linux/app/Modules.cpp` in the Layla repository), and it is written
against that host's module API (`layla_host_api`: `api/NativeModule.h`, `api/Paths.h`,
`api/Http.h`).

- **Paths are the system's own.** JavaScript gives and receives `/home/me/file`. A `file://` URI
  is accepted wherever a path is.
- **Folders.** `DocumentDirectoryPath`, `CachesDirectoryPath`, `TemporaryDirectoryPath` and
  `RoamingDirectoryPath` are the host's app folders (under `$XDG_DATA_HOME/Layla` and
  `$XDG_CACHE_HOME/Layla`). Downloads, Documents and Pictures are the user's XDG folders.
- **Errors** carry Node's codes (`ENOENT`, `EISDIR`, `EACCES`, …), as on the other platforms.
- **Times.** `stat` has no creation time on Linux, so `ctime` is the status-change time, and
  `touch` sets the modification time only.
- **Hashes:** md5, sha1, sha256, sha384, sha512 (as on Windows, no sha224).
- **Not implemented:** `uploadFiles` and `pickFile` reject with `ERR_UNSUPPORTED`. Layla picks
  files through its own file-pickers module. The Android and iOS only methods answer as they do
  on Windows.

Tests live with the host: `linux/js/fs-test.js` and `linux/tests/fs.script` in the Layla
repository (`linux/scripts/test.sh fs`).
