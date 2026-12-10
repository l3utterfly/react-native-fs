#include "pch.h"

#include "ReactNativeFs.h"

#include <filesystem>
#include <sstream>
#include <stack>
#include <vector>
#include <windows.h>
#include <winrt/Windows.Storage.FileProperties.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Storage.h>

#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Headers.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Pickers.h>
#include <winrt/Windows.Storage.AccessCache.h>
#include <Shobjidl.h>
#include <ShlObj.h>

#include "RNFSException.h"

using namespace winrt;
using namespace winrt::Windows::ApplicationModel;
using namespace winrt::Windows::Storage;
using namespace winrt::Windows::Storage::Streams;
using namespace winrt::Windows::Storage::Pickers;
using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Web::Http;

namespace winrt::ReactNativeFs
{

// See https://microsoft.github.io/react-native-windows/docs/native-platform for help writing native modules
template <typename TPicker>
bool TryInitializePickerWindow(TPicker const& picker)
{
    auto hwnd = ::GetActiveWindow();
    if (!hwnd)
    {
        hwnd = ::GetForegroundWindow();
        if (!hwnd)
        {
            return false;
        }
    }

    auto initializeWithWindow{ picker.as<::IInitializeWithWindow>() };
    winrt::check_hresult(initializeWithWindow->Initialize(hwnd));
    return true;
}

std::string GetMainBundlePath() noexcept
{
    try
    {
        return to_string(Package::Current().InstalledLocation().Path());
    }
    catch (const hresult_error&)
    {
        std::wstring executablePath(MAX_PATH, L'\0');
        DWORD length = ::GetModuleFileNameW(nullptr, executablePath.data(), static_cast<DWORD>(executablePath.size()));
        while (length == executablePath.size())
        {
            executablePath.resize(executablePath.size() * 2);
            length = ::GetModuleFileNameW(nullptr, executablePath.data(), static_cast<DWORD>(executablePath.size()));
        }

        if (length == 0)
        {
            return {};
        }

        executablePath.resize(length);
        auto bundlePath = std::filesystem::path(executablePath).parent_path();
        bundlePath.make_preferred();
        return bundlePath.empty() ? std::string{} : winrt::to_string(winrt::hstring(bundlePath.c_str()));
    }
}

union touchTime {
    int64_t initialTime;
    DWORD splitTime[2];
};

//
// For downloads and uploads
//
CancellationDisposable::CancellationDisposable(IAsyncInfo const& async, std::function<void()>&& onCancel) noexcept
    : m_async{ async }
    , m_onCancel{ std::move(onCancel) }
{
}

CancellationDisposable::CancellationDisposable(CancellationDisposable&& other) noexcept
    : m_async{ std::move(other.m_async) }
    , m_onCancel{ std::move(other.m_onCancel) }
{
}

CancellationDisposable& CancellationDisposable::operator=(CancellationDisposable&& other) noexcept
{
    if (this != &other)
    {
        CancellationDisposable temp{ std::move(*this) };
        m_async = std::move(other.m_async);
        m_onCancel = std::move(other.m_onCancel);
    }
    return *this;
}

CancellationDisposable::~CancellationDisposable() noexcept
{
    Cancel();
}

void CancellationDisposable::Cancel() noexcept
{
    if (m_async)
    {
        if (m_async.Status() == AsyncStatus::Started)
        {
            m_async.Cancel();
        }

        if (m_onCancel)
        {
            m_onCancel();
        }
    }
}

TaskCancellationManager::~TaskCancellationManager() noexcept
{
    // Do the explicit cleaning to make sure that CancellationDisposable
    // destructors run while this instance still has valid fields because
    // they are used by the onCancel callback.
    // We also want to clear the m_pendingTasks before running the
    // CancellationDisposable destructors since they touch the m_pendingTasks.
    std::map<JobId, CancellationDisposable> pendingTasks;
    {
        std::scoped_lock lock{ m_mutex };
        pendingTasks = std::move(m_pendingTasks);
    }
}

IAsyncAction TaskCancellationManager::Add(JobId jobId, IAsyncAction const& asyncAction) noexcept
{
    std::scoped_lock lock{ m_mutex };
    m_pendingTasks.try_emplace(jobId, asyncAction, [this, jobId]()
        {
            Cancel(jobId);
        });
    return asyncAction;
}

void TaskCancellationManager::Cancel(JobId jobId) noexcept
{
    // The destructor of the token does the cancellation. We must do it outside of lock.
    CancellationDisposable token;

    {
        std::scoped_lock lock{ m_mutex };
        if (!m_pendingTasks.empty())
        {
            if (auto it = m_pendingTasks.find(jobId); it != m_pendingTasks.end())
            {
                token = std::move(it->second);
                m_pendingTasks.erase(it);
            }
        }
    }
}

//
// For stat implementation
//
struct handle_closer
{
    void operator()(HANDLE h) noexcept
    {
        assert(h != INVALID_HANDLE_VALUE); if (h) CloseHandle(h);
    }
};

static inline HANDLE safe_handle(HANDLE h) noexcept
{
    return (h == INVALID_HANDLE_VALUE) ? nullptr : h;
}

void ReactNativeFs::Initialize(React::ReactContext const &reactContext) noexcept {
  m_context = reactContext;
}

// A packaged app keeps its data in the package's ApplicationData folders. Without package identity
// (a loose or Steam build) ApplicationData::Current() throws, and the data lives in
// %LOCALAPPDATA%\<executable name>\ under the package's own folder names (LocalState, LocalCache,
// TempState, RoamingState): the layout every Layla Windows module follows, see windows/README.md.
template <typename TPackaged>
std::wstring AppDataFolder(const wchar_t* unpackagedName, TPackaged&& packaged) noexcept
{
    try
    {
        return std::wstring{ packaged(ApplicationData::Current()).Path() };
    }
    catch (const hresult_error&)
    {
    }
    try
    {
        std::filesystem::path root;
        PWSTR localAppData = nullptr;
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &localAppData)))
        {
            root = localAppData;
        }
        ::CoTaskMemFree(localAppData);
        wchar_t executable[MAX_PATH]{};
        ::GetModuleFileNameW(nullptr, executable, MAX_PATH);
        const auto folder = root / std::filesystem::path{ executable }.stem() / unpackagedName;
        std::error_code ignored;
        std::filesystem::create_directories(folder, ignored);
        return folder.wstring();
    }
    catch (...)
    {
        return {};
    }
}

std::wstring LocalDataFolder() noexcept
{
    return AppDataFolder(L"LocalState", [](ApplicationData const& data) { return data.LocalFolder(); });
}

// The user's own folders. UserDataPaths is asked first so packaged results stay as they were.
template <typename TPackaged>
std::string UserFolder(REFKNOWNFOLDERID unpackagedFolder, TPackaged&& packaged) noexcept
{
    try
    {
        return to_string(packaged(UserDataPaths::GetDefault()));
    }
    catch (const hresult_error&)
    {
    }
    PWSTR path = nullptr;
    std::string result;
    if (SUCCEEDED(::SHGetKnownFolderPath(unpackagedFolder, 0, nullptr, &path)))
    {
        result = to_string(path);
    }
    ::CoTaskMemFree(path);
    return result;
}

//
// RNFS implementations
//
ReactNativeFsSpec_Constants ReactNativeFs::GetConstants() noexcept
{
    ReactNativeFsSpec_Constants res;
    res.MainBundlePath = GetMainBundlePath();
    res.CachesDirectoryPath = to_string(AppDataFolder(L"LocalCache", [](ApplicationData const& data) { return data.LocalCacheFolder(); }));
    res.DocumentDirectoryPath = to_string(LocalDataFolder());
    res.DownloadDirectoryPath = UserFolder(FOLDERID_Downloads, [](UserDataPaths const& paths) { return paths.Downloads(); });
    res.ExternalDirectoryPath = UserFolder(FOLDERID_Documents, [](UserDataPaths const& paths) { return paths.Documents(); });
    res.TemporaryDirectoryPath = to_string(AppDataFolder(L"TempState", [](ApplicationData const& data) { return data.TemporaryFolder(); }));
    res.PicturesDirectoryPath = UserFolder(FOLDERID_Pictures, [](UserDataPaths const& paths) { return paths.Pictures(); });
    // TODO: Check to see if these can be accessed after package created
    res.RoamingDirectoryPath = to_string(AppDataFolder(L"RoamingState", [](ApplicationData const& data) { return data.RoamingFolder(); }));
    res.FileTypeRegular = "0";
    res.FileTypeDirectory = "1";
    return res;
}

// ---- Layla: Win32 long-path helpers ----
// mkdir, copyFile, moveFile, unlink and stat use Win32 with extended-length paths.
// Upstream's StorageFolder/StorageFile calls fail past MAX_PATH ("The filename or
// extension is too long"), which deep trees such as a workspace node_modules exceed.

// Absolute, '\'-separated and lexically normal; a trailing separator is dropped except
// on a root. Relative paths are rejected, as the app only passes absolute ones.
static std::filesystem::path LaylaNormalPath(std::wstring const& value)
{
    std::filesystem::path path(value);
    path.make_preferred();
    if (value.empty() || !path.is_absolute()) {
        winrt::throw_hresult(E_INVALIDARG);
    }
    path = path.lexically_normal();
    if (!path.has_filename() && path.has_relative_path()) {
        path = path.parent_path();
    }
    return path;
}

// The extended-length spelling of a normal path, for native calls only.
static std::wstring LaylaExtendedPath(std::filesystem::path const& path)
{
    std::wstring native = path.wstring();
    if (native.rfind(L"\\\\?\\", 0) == 0) return native;
    return native.rfind(L"\\\\", 0) == 0
        ? L"\\\\?\\UNC\\" + native.substr(2)
        : L"\\\\?\\" + native;
}

[[noreturn]] static void LaylaThrowWin32(DWORD error)
{
    winrt::throw_hresult(HRESULT_FROM_WIN32(error));
}

// Deletes a file or a whole directory tree. Links and junctions are removed themselves,
// never what they point at. Read-only files are deleted too, as on Android and iOS.
static void LaylaRemoveItem(std::wstring const& path, DWORD attributes)
{
    if (attributes & FILE_ATTRIBUTE_READONLY) {
        ::SetFileAttributesW(path.c_str(), attributes & ~FILE_ATTRIBUTE_READONLY);
    }
    const bool directory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (directory && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        std::vector<std::pair<std::wstring, DWORD>> children;
        WIN32_FIND_DATAW data{};
        HANDLE search = ::FindFirstFileExW((path + L"\\*").c_str(), FindExInfoBasic, &data,
            FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (search == INVALID_HANDLE_VALUE) {
            const auto error = ::GetLastError();
            if (error != ERROR_FILE_NOT_FOUND) LaylaThrowWin32(error);
        }
        else {
            do {
                if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
                children.emplace_back(path + L"\\" + data.cFileName, data.dwFileAttributes);
            } while (::FindNextFileW(search, &data));
            const auto error = ::GetLastError();
            ::FindClose(search);
            if (error != ERROR_NO_MORE_FILES) LaylaThrowWin32(error);
        }
        // Delete after enumerating, so removals never disturb the open search.
        for (auto const& [child, childAttributes] : children) {
            LaylaRemoveItem(child, childAttributes);
        }
    }
    if (!(directory ? ::RemoveDirectoryW(path.c_str()) : ::DeleteFileW(path.c_str()))) {
        LaylaThrowWin32(::GetLastError());
    }
}
// ---- end Layla Win32 long-path helpers ----

winrt::fire_and_forget ReactNativeFs::mkdir(
  std::wstring directory,
  ReactNativeFsSpec_MkdirOptionsT options,
  ReactPromise<void> promise
) noexcept
try
{
    co_await winrt::resume_background();

    // Like `mkdir -p`: create every missing ancestor; an existing directory is fine.
    const auto path = LaylaNormalPath(directory);
    std::vector<std::wstring> missing;
    for (auto current = path; ; current = current.parent_path()) {
        const auto native = LaylaExtendedPath(current);
        const auto attributes = ::GetFileAttributesW(native.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES) {
            if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) LaylaThrowWin32(ERROR_ALREADY_EXISTS);
            break;
        }
        const auto error = ::GetLastError();
        if ((error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) || !current.has_relative_path()) {
            LaylaThrowWin32(error);
        }
        missing.push_back(native);
    }
    for (auto item = missing.rbegin(); item != missing.rend(); ++item) {
        if (!::CreateDirectoryW(item->c_str(), nullptr) && ::GetLastError() != ERROR_ALREADY_EXISTS) {
            LaylaThrowWin32(::GetLastError());
        }
    }
    promise.Resolve();
}
catch (const hresult_error& ex)
{
    // "Unexpected error while making directory."
    promise.Reject( winrt::to_string(ex.message()).c_str() );
}
catch (...)
{
    promise.Reject("Unexpected error while making directory.");
}

winrt::fire_and_forget ReactNativeFs::moveFile(
  std::wstring srcPath,
  std::wstring destPath,
  ReactNativeFsSpec_FileOptionsT options,
  ReactPromise<void> promise
) noexcept
try
{
    co_await winrt::resume_background();

    const auto source = LaylaExtendedPath(LaylaNormalPath(srcPath));
    const auto target = LaylaExtendedPath(LaylaNormalPath(destPath));
    const auto attributes = ::GetFileAttributesW(source.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) LaylaThrowWin32(::GetLastError());
    // A directory is renamed as a whole tree; that needs the same volume and fails rather
    // than replacing an existing destination. Files replace an existing file and may
    // cross volumes, like StorageFile::MoveAsync with ReplaceExisting did.
    const DWORD flags = (attributes & FILE_ATTRIBUTE_DIRECTORY)
        ? 0 : MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED;
    if (!::MoveFileExW(source.c_str(), target.c_str(), flags)) LaylaThrowWin32(::GetLastError());

    promise.Resolve();
}
catch (const hresult_error& ex)
{
    // "Failed to move file."
    promise.Reject(winrt::to_string(ex.message()).c_str());
}
catch (...)
{
    promise.Reject("Failed to move file.");
}

winrt::fire_and_forget ReactNativeFs::copyFile(
  std::wstring srcPath,
  std::wstring destPath,
  ReactNativeFsSpec_FileOptionsT options,
  ReactPromise<void> promise
) noexcept
try
{
    co_await winrt::resume_background();

    const auto source = LaylaExtendedPath(LaylaNormalPath(srcPath));
    const auto target = LaylaExtendedPath(LaylaNormalPath(destPath));
    const auto attributes = ::GetFileAttributesW(source.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) LaylaThrowWin32(::GetLastError());
    // Only files, as before (StorageFolder::GetFileAsync rejected folders).
    if (attributes & FILE_ATTRIBUTE_DIRECTORY) winrt::throw_hresult(E_INVALIDARG);
    // Replaces an existing destination file; the destination folder must exist.
    if (!::CopyFileExW(source.c_str(), target.c_str(), nullptr, nullptr, nullptr, 0)) {
        LaylaThrowWin32(::GetLastError());
    }

    promise.Resolve();
}
catch (const hresult_error& ex)
{
    // "Failed to copy file."
    promise.Reject(winrt::to_string(ex.message()).c_str());
}
catch (...)
{
    promise.Reject("Failed to copy file.");
}

void ReactNativeFs::copyFileAssets(std::string from, std::string into, ::React::ReactPromise<void>&& result) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::copyFileRes(std::string from, std::string into, ::React::ReactPromise<void>&& result) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::existsAssets(std::string path, ::React::ReactPromise<bool>&& result) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::existsRes(std::string path, ::React::ReactPromise<bool>&& result) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::getAllExternalFilesDirs(::React::ReactPromise<std::vector<std::string>>&& result) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::readFileAssets(std::string path, ::React::ReactPromise<std::string>&& result) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::readFileRes(std::string path, ::React::ReactPromise<std::string>&& result) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::readDirAssets(
  std::string path,
  ::React::ReactPromise<std::vector<ReactNativeFsSpec_NativeReadDirResItemT>>&& result
) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::scanFile(std::string path, ::React::ReactPromise<std::optional<std::string>>&& result) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::setReadable(
  std::string filepath,
  bool readable,
  bool ownerOnly,
  ::React::ReactPromise<bool>&& result
) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::copyAssetsFileIOS(
  std::string imageUri,
  std::string destPath,
  double width,
  double height,
  double scale,
  double compression,
  std::string resizeMode,
  ::React::ReactPromise<std::string>&& result
) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::copyAssetsVideoIOS(
  std::string imageUri,
  std::string destPath,
  ::React::ReactPromise<std::string>&& result
) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::completeHandlerIOS(double jobId) noexcept {}

void ReactNativeFs::isResumable(double jobId, ::React::ReactPromise<bool>&& result) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::pathForBundle(std::string bundle, ::React::ReactPromise<std::string>&& result) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::pathForGroup(std::string group, ::React::ReactPromise<std::string>&& result) noexcept {
  result.Reject("Not implemented");
}

void ReactNativeFs::resumeDownload(double jobId) noexcept {}

winrt::fire_and_forget ReactNativeFs::copyFolder(
    std::wstring srcFolderPath,
    std::wstring destFolderPath,
    ReactPromise<void> promise) noexcept
try
{
    std::filesystem::path srcPath{ srcFolderPath };
    srcPath.make_preferred();
    std::filesystem::path destPath{ destFolderPath };
    destPath.make_preferred();

    StorageFolder srcFolder{ co_await StorageFolder::GetFolderFromPathAsync(winrt::to_hstring(srcPath.c_str())) };
    StorageFolder destFolder{ co_await StorageFolder::GetFolderFromPathAsync(winrt::to_hstring(destPath.c_str())) };

    auto items{ co_await srcFolder.GetItemsAsync() };
    for (auto item : items)
    {
        if (item.IsOfType(StorageItemTypes::File))
        {
            StorageFile file{ co_await StorageFile::GetFileFromPathAsync(item.Path()) };
            co_await file.CopyAsync(destFolder, file.Name(), NameCollisionOption::ReplaceExisting);
        }
        else if (item.IsOfType(StorageItemTypes::Folder))
        {
            StorageFolder src{ co_await StorageFolder::GetFolderFromPathAsync(item.Path()) };
            StorageFolder dest{ co_await destFolder.CreateFolderAsync(item.Name(), CreationCollisionOption::OpenIfExists) };
            copyFolderHelper(src, dest);
        }
    }

    promise.Resolve();
    co_return;
}
catch (const hresult_error& ex)
{
    // "Failed to copy file."
    promise.Reject(winrt::to_string(ex.message()).c_str());
}

winrt::fire_and_forget ReactNativeFs::copyFolderHelper(
    winrt::Windows::Storage::StorageFolder src,
    winrt::Windows::Storage::StorageFolder dest) noexcept
try
{
    auto items{ co_await src.GetItemsAsync() };
    for (auto item : items)
    {
        if (item.IsOfType(StorageItemTypes::File))
        {
            StorageFile file{ co_await StorageFile::GetFileFromPathAsync(item.Path()) };
            co_await file.CopyAsync(dest, file.Name(), NameCollisionOption::ReplaceExisting);
        }
        else if (item.IsOfType(StorageItemTypes::Folder))
        {
            StorageFolder srcFolder{ co_await StorageFolder::GetFolderFromPathAsync(item.Path()) };
            StorageFolder destFolder{ co_await dest.CreateFolderAsync(item.Name(), CreationCollisionOption::OpenIfExists) };
            copyFolderHelper(srcFolder, destFolder);
        }
    }
}
catch (...)
{
    co_return;
}

winrt::fire_and_forget ReactNativeFs::getFSInfo(
  ReactPromise<ReactNativeFsSpec_FSInfoResultT> promise
) noexcept
try
{
    StorageFolder localFolder{ nullptr };
    try
    {
        localFolder = Windows::Storage::ApplicationData::Current().LocalFolder();
    }
    catch (const hresult_error&)
    {
        // No package identity: measure the volume of the unpackaged data folder (see AppDataFolder).
    }
    if (!localFolder)
    {
        ULARGE_INTEGER freeBytes{}, totalBytes{};
        if (!::GetDiskFreeSpaceExW(LocalDataFolder().c_str(), &freeBytes, &totalBytes, nullptr))
        {
            throw_last_error();
        }
        ReactNativeFsSpec_FSInfoResultT unpackaged;
        unpackaged.freeSpace = static_cast<double>(freeBytes.QuadPart);
        unpackaged.totalSpace = static_cast<double>(totalBytes.QuadPart);
        promise.Resolve(unpackaged);
        co_return;
    }
    auto properties{ co_await localFolder.Properties().RetrievePropertiesAsync({L"System.FreeSpace", L"System.Capacity"}) };

    ReactNativeFsSpec_FSInfoResultT result;
    result.freeSpace = unbox_value<uint64_t>(properties.Lookup(L"System.FreeSpace"));
    result.totalSpace = unbox_value<uint64_t>(properties.Lookup(L"System.Capacity"));

    promise.Resolve(result);
}
catch (const hresult_error& ex)
{
    // "Failed to retrieve file system info."
    promise.Reject(winrt::to_string(ex.message()).c_str());
}

winrt::fire_and_forget ReactNativeFs::unlink(std::wstring filePath, ReactPromise<void> promise) noexcept
try
{
    co_await winrt::resume_background();

    const auto path = LaylaNormalPath(filePath);
    // Never recurse through a whole drive or share.
    if (!path.has_relative_path()) winrt::throw_hresult(E_INVALIDARG);
    const auto native = LaylaExtendedPath(path);
    const auto attributes = ::GetFileAttributesW(native.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) LaylaThrowWin32(::GetLastError());
    // Deletes permanently and recursively, like Android and iOS (upstream's
    // StorageItem::DeleteAsync could send items to the Recycle Bin).
    LaylaRemoveItem(native, attributes);

    promise.Resolve();
}
catch (const hresult_error& ex)
{
    hresult result{ ex.code() };
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || result == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) // FileNotFoundException
    {
        promise.Reject(ReactError{ "ENOENT", "ENOENT: no such file or directory, open " + winrt::to_string(filePath) });
    }
    else
    {
        // "Failed to unlink file"
        promise.Reject( winrt::to_string(ex.message()).c_str() );
    }
}
catch (...)
{
    promise.Reject("Failed to unlink file");
}


winrt::fire_and_forget ReactNativeFs::exists(std::wstring filePath, ReactPromise<bool> promise) noexcept
try
{
    // Like Android's File.exists and iOS's fileExistsAtPath, any path that does
    // not name an existing item resolves false: a missing parent directory, or
    // invalid syntax such as `${dir}/https://host/icon.jpg`. Upstream rejected
    // everything except ERROR_FILE_NOT_FOUND.
    co_await winrt::resume_background();

    std::filesystem::path path(filePath);
    path.make_preferred();
    if (!path.is_absolute()) {
        promise.Resolve(false);
        co_return;
    }
    path = path.lexically_normal();
    // Accept a trailing separator on files and folders, except on a root.
    if (!path.has_filename() && path.has_relative_path()) {
        path = path.parent_path();
    }

    std::wstring nativePath = path.wstring();
    if (nativePath.rfind(L"\\\\?\\", 0) != 0) {
        nativePath = nativePath.rfind(L"\\\\", 0) == 0
            ? L"\\\\?\\UNC\\" + nativePath.substr(2)
            : L"\\\\?\\" + nativePath;
    }
    promise.Resolve(::GetFileAttributesW(nativePath.c_str()) != INVALID_FILE_ATTRIBUTES);
}
catch (...)
{
    promise.Resolve(false);
}


void ReactNativeFs::stopDownload(double jobID) noexcept
{
    m_tasks.Cancel(jobID);
}


void ReactNativeFs::stopUpload(double jobID) noexcept
{
    m_tasks.Cancel(jobID);
}


winrt::fire_and_forget ReactNativeFs::readFile(std::wstring filePath, ReactPromise<std::string> promise) noexcept
try
{
    winrt::hstring directoryPath, fileName;
    splitPath(filePath, directoryPath, fileName);

    StorageFolder folder{ co_await StorageFolder::GetFolderFromPathAsync(directoryPath) };
    StorageFile file{ co_await folder.GetFileAsync(fileName) };

    Streams::IBuffer buffer{ co_await FileIO::ReadBufferAsync(file) };
    winrt::hstring base64Content{ Cryptography::CryptographicBuffer::EncodeToBase64String(buffer) };
    promise.Resolve(winrt::to_string(base64Content));
}
catch (const hresult_error& ex)
{
    hresult result{ ex.code() };
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) // FileNotFoundException
    {
        promise.Reject(ReactError{ "ENOENT", "ENOENT: no such file or directory, open " + winrt::to_string(filePath) });
    }
    else if (result == HRESULT_FROM_WIN32(E_ACCESSDENIED)) // UnauthorizedAccessException
    {
        promise.Reject(ReactError{ "EISDIR", "EISDIR: illegal operation on a directory, read" });
    }
    else
    {
        // "Failed to read file."
        promise.Reject(winrt::to_string(ex.message()).c_str());
    }
}


winrt::fire_and_forget ReactNativeFs::stat(
  std::wstring filePath,
  ReactPromise<ReactNativeFsSpec_NativeStatResultT> promise
) noexcept
try
{
    co_await winrt::resume_background();

    WIN32_FILE_ATTRIBUTE_DATA data{};
    const auto native = LaylaExtendedPath(LaylaNormalPath(filePath));
    if (!::GetFileAttributesExW(native.c_str(), GetFileExInfoStandard, &data)) {
        LaylaThrowWin32(::GetLastError());
    }
    const bool directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const auto modified = static_cast<int64_t>(
        (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime);
    ReactNativeFsSpec_NativeStatResultT fileInfo;
    fileInfo.ctime = static_cast<double>(winrt::clock::to_time_t(winrt::clock::from_file_time(data.ftCreationTime)));
    // Fractional seconds, so a touch -> stat round trip keeps its milliseconds.
    fileInfo.mtime = (modified - UNIX_EPOCH_IN_WINRT_INTERVAL) / 10000000.0;
    fileInfo.size = directory ? 0 : static_cast<double>(
        (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow);
    fileInfo.type = directory ? "1" : "0";
    promise.Resolve(fileInfo);
}
catch (...)
{
    promise.Reject(ReactError{ "ENOENT", "ENOENT: no such file or directory, open " + winrt::to_string(filePath) });
}

winrt::fire_and_forget ReactNativeFs::readDir(
  std::wstring directory,
  ::React::ReactPromise<std::vector<ReactNativeFsSpec_NativeReadDirResItemT>> promise
) noexcept
try
{
    // Win32 enumeration is synchronous; keep it off the calling JS thread.
    co_await winrt::resume_background();

    std::filesystem::path path(directory);
    path.make_preferred();
    if (!path.is_absolute()) {
        winrt::throw_hresult(E_INVALIDARG);
    }
    path = path.lexically_normal();

    // Extended paths also support deep app-data trees and UNC shares. Return
    // the caller's normalized path, rather than adding this prefix to JS paths.
    std::wstring nativePath = path.wstring();
    if (nativePath.rfind(L"\\\\?\\", 0) != 0) {
        nativePath = nativePath.rfind(L"\\\\", 0) == 0
            ? L"\\\\?\\UNC\\" + nativePath.substr(2)
            : L"\\\\?\\" + nativePath;
    }
    const auto attributes = ::GetFileAttributesW(nativePath.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        winrt::throw_hresult(HRESULT_FROM_WIN32(::GetLastError()));
    }
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_DIRECTORY));
    }

    std::vector<ReactNativeFsSpec_NativeReadDirResItemT> resultsArray;
    WIN32_FIND_DATAW data{};
    const auto pattern = std::filesystem::path(nativePath) / L"*";
    struct FindHandle {
        HANDLE value;
        ~FindHandle() { if (value != INVALID_HANDLE_VALUE) ::FindClose(value); }
    } search{ ::FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data,
        FindExSearchNameMatch, nullptr, 0) };

    if (search.value == INVALID_HANDLE_VALUE) {
        const auto error = ::GetLastError();
        // A valid empty directory resolves to []; missing paths still reject.
        if (error != ERROR_FILE_NOT_FOUND) {
            winrt::throw_hresult(HRESULT_FROM_WIN32(error));
        }
        if (::GetFileAttributesW(nativePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            winrt::throw_hresult(HRESULT_FROM_WIN32(::GetLastError()));
        }
    }
    else {
        do {
            if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
            // Match StorageFolder::GetItemsAsync's existing Windows visibility.
            if (data.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;

            const bool isDirectory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            ReactNativeFsSpec_NativeReadDirResItemT itemInfo{};
            itemInfo.ctime = static_cast<double>(winrt::clock::to_time_t(winrt::clock::from_file_time(data.ftCreationTime)));
            itemInfo.mtime = static_cast<double>(winrt::clock::to_time_t(winrt::clock::from_file_time(data.ftLastWriteTime)));
            itemInfo.name = winrt::to_string(data.cFileName);
            itemInfo.path = winrt::to_string((path / data.cFileName).wstring());
            itemInfo.size = isDirectory ? 0 : static_cast<double>(
                (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow);
            itemInfo.type = isDirectory ? "1" : "0";
            resultsArray.push_back(std::move(itemInfo));
        } while (::FindNextFileW(search.value, &data));

        const auto error = ::GetLastError();
        if (error != ERROR_NO_MORE_FILES) {
            winrt::throw_hresult(HRESULT_FROM_WIN32(error));
        }
    }

    promise.Resolve(resultsArray);
}
catch (const hresult_error& ex)
{
    // "Failed to read directory."
    promise.Reject(winrt::to_string(ex.message()).c_str());
}
catch (const std::exception& ex)
{
    promise.Reject(ex.what());
}
catch (...)
{
    promise.Reject("Failed to read directory.");
}

winrt::fire_and_forget ReactNativeFs::read(
  std::wstring filePath,
  double length,
  double position,
  ::React::ReactPromise<std::string> promise
) noexcept
try
{
    winrt::hstring directoryPath, fileName;
    splitPath(filePath, directoryPath, fileName);

    StorageFolder folder{ co_await StorageFolder::GetFolderFromPathAsync(directoryPath) };
    StorageFile file{ co_await folder.GetFileAsync(fileName) };

    Streams::Buffer buffer{ static_cast<uint32_t>(length) };

    Streams::IRandomAccessStream stream{ co_await file.OpenReadAsync() };
    stream.Seek(position);

    // ReadAsync may fill and return a different buffer; encoding before it
    // completes returns an empty string.
    Streams::IBuffer data{ co_await stream.ReadAsync(buffer, static_cast<uint32_t>(length), Streams::InputStreamOptions::None) };
    std::string result{ winrt::to_string(Cryptography::CryptographicBuffer::EncodeToBase64String(data)) };

    promise.Resolve(result);
}
catch (const hresult_error& ex)
{
    hresult result{ ex.code() };
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) // FileNotFoundException
    {
        promise.Reject(ReactError{ "ENOENT", "ENOENT: no such file or directory, open " + winrt::to_string(filePath) });
    }
    else if (result == HRESULT_FROM_WIN32(E_ACCESSDENIED)) // UnauthorizedAccessException
    {
        promise.Reject(ReactError{"EISDIR", "EISDIR: Could not open file for reading" });
    }
    else
    {
        // "Failed to read from file."
        promise.Reject(winrt::to_string(ex.message()).c_str());
    }
}


winrt::fire_and_forget ReactNativeFs::hash(std::wstring filePath, std::string algorithm, ReactPromise<std::string> promise) noexcept
try
{
    // Note: SHA224 is not part of winrt
    if (algorithm.compare("sha224") == 0)
    {
        promise.Reject(ReactError{ "Error", "WinRT does not offer sha224 encryption." });
        co_return;
    }

    winrt::hstring directoryPath, fileName;
    splitPath(filePath, directoryPath, fileName);

    StorageFolder folder{ co_await StorageFolder::GetFolderFromPathAsync(directoryPath) };
    StorageFile file{ co_await folder.GetFileAsync(fileName) };

    auto search{ availableHashes.find(algorithm) };
    if (search == availableHashes.end())
    {
        promise.Reject(ReactError{ "Error", "Invalid hash algorithm " + algorithm});
        co_return;
    }

    CryptographyCore::HashAlgorithmProvider provider{ search->second() };
    Streams::IBuffer buffer{ co_await FileIO::ReadBufferAsync(file) };

    auto hashedBuffer{ provider.HashData(buffer) };
    auto result{ winrt::to_string(Cryptography::CryptographicBuffer::EncodeToHexString(hashedBuffer)) };

    promise.Resolve(result);
}
catch (const hresult_error& ex)
{
    hresult result{ ex.code() };
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) // FileNotFoundException
    {
        promise.Reject(ReactError{ "ENOENT", "ENOENT: no such file or directory, open " + winrt::to_string(filePath) });
    }
    else if (result == HRESULT_FROM_WIN32(E_ACCESSDENIED)) // UnauthorizedAccessException
    {
        promise.Reject(ReactError{ "EISDIR", "EISDIR: illegal operation on a directory, read" });
    }
    else
    {
        // "Failed to get checksum from file."
        promise.Reject(winrt::to_string(ex.message()).c_str());
    }
}

winrt::fire_and_forget ReactNativeFs::writeFile(
  std::wstring filePath,
  std::wstring base64Content,
  ReactNativeFsSpec_FileOptionsT options,
  ReactPromise<void> promise
) noexcept
try
{
    winrt::hstring base64ContentStr{ base64Content };
    Streams::IBuffer buffer{ Cryptography::CryptographicBuffer::DecodeFromBase64String(base64ContentStr) };

    winrt::hstring directoryPath, fileName;
    splitPath(filePath, directoryPath, fileName);

    StorageFolder folder{ co_await StorageFolder::GetFolderFromPathAsync(directoryPath) };
    StorageFile file{ co_await folder.CreateFileAsync(fileName, CreationCollisionOption::ReplaceExisting) };

    Streams::IRandomAccessStream stream{ co_await file.OpenAsync(FileAccessMode::ReadWrite) };
    // DecodeFromBase64String("") returns null, and WriteAsync(null) fails with E_POINTER
    // ("Invalid pointer"). Empty content leaves the newly created, empty file.
    if (buffer) {
        co_await stream.WriteAsync(buffer);
    }

    promise.Resolve();
}
catch (const hresult_error& ex)
{
    hresult result{ ex.code() };
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) // FileNotFoundException
    {
        promise.Reject(ReactError{ "ENOENT", "ENOENT: no such file or directory, open " + winrt::to_string(filePath) });
    }
    else
    {
        // Failed to write to file."
        promise.Reject(winrt::to_string(ex.message()).c_str());
    }
}


winrt::fire_and_forget ReactNativeFs::appendFile(std::wstring filePath, std::wstring base64Content, ReactPromise<void> promise) noexcept
try
{
    size_t fileLength = filePath.length();
    bool hasTrailingSlash{ filePath[fileLength - 1] == '\\' || filePath[fileLength - 1] == '/' };
    std::filesystem::path path(hasTrailingSlash ? filePath.substr(0, fileLength - 1) : filePath);

    winrt::hstring directoryPath, fileName;
    splitPath(filePath, directoryPath, fileName);

    StorageFolder folder{ co_await StorageFolder::GetFolderFromPathAsync(directoryPath) };
    StorageFile file{ co_await folder.CreateFileAsync(fileName, CreationCollisionOption::OpenIfExists) };

    winrt::hstring base64ContentStr{ base64Content };
    Streams::IBuffer buffer{ Cryptography::CryptographicBuffer::DecodeFromBase64String(base64ContentStr) };
    Streams::IRandomAccessStream stream{ co_await file.OpenAsync(FileAccessMode::ReadWrite) };

    stream.Seek(stream.Size()); // Writes to end of file
    // Null for empty content (see writeFile): appending nothing is a no-op.
    if (buffer) {
        co_await stream.WriteAsync(buffer);
    }

    promise.Resolve();
}
catch (const hresult_error& ex)
{
    hresult result{ ex.code() };
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) // FileNotFoundException
    {
        promise.Reject(ReactError{ "ENOENT", "ENOENT: no such file or directory, open " + winrt::to_string(filePath) });
    }
    else
    {
        // "Failed to append to file."
        promise.Reject(winrt::to_string(ex.message()).c_str());
    }
}

winrt::fire_and_forget ReactNativeFs::write(
  std::wstring filePath,
  std::wstring base64Content,
  double position,
  ReactPromise<void> promise
) noexcept
try
{
    winrt::hstring directoryPath, fileName;
    splitPath(filePath, directoryPath, fileName);

    StorageFolder folder{ co_await StorageFolder::GetFolderFromPathAsync(directoryPath) };
    StorageFile file{ co_await folder.CreateFileAsync(fileName, CreationCollisionOption::OpenIfExists) };

    winrt::hstring base64ContentStr{ base64Content };
    Streams::IBuffer buffer{ Cryptography::CryptographicBuffer::DecodeFromBase64String(base64ContentStr) };
    Streams::IRandomAccessStream stream{ co_await file.OpenAsync(FileAccessMode::ReadWrite) };

    if (position < 0)
    {
        stream.Seek(stream.Size()); // Writes to end of file
    }
    else
    {
        stream.Seek(position);
    }
    // Null for empty content (see writeFile): writing nothing is a no-op.
    if (buffer) {
        co_await stream.WriteAsync(buffer);
    }
    promise.Resolve();
}
catch (const hresult_error& ex)
{
    hresult result{ ex.code() };
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) // FileNotFoundException
    {
        promise.Reject(ReactError{ "ENOENT", "ENOENT: no such file or directory, open " + winrt::to_string(filePath) });
    }
    else
    {
        // Failed to write to file."
        promise.Reject(winrt::to_string(ex.message()).c_str());
    }
}


winrt::fire_and_forget ReactNativeFs::downloadFile(
  ReactNativeFsSpec_NativeDownloadFileOptionsT options,
  ReactPromise<ReactNativeFsSpec_DownloadResultT> promise
) noexcept
{
    //JobID
    auto jobId{ options.jobId };
    try
    {
        //Filepath
        std::wstring filePath = winrt::to_hstring(options.toFile).c_str();
        std::filesystem::path path(filePath);
        path.make_preferred();
        if (path.filename().empty())
        {
            promise.Reject("Failed to determine filename in path");
            co_return;
        }
        // StorageFolder::GetFolderFromPathAsync rejects '/' separators.
        filePath = path.wstring();

        //URL
        std::string fromURLString{ options.fromUrl };
        auto URLForURI = winrt::to_hstring(fromURLString);
        Uri uri{ URLForURI };

        //Headers
        auto const& headers{ options.headers.AsObject() };

        //Progress Interval
        auto progressInterval{ static_cast<uint64_t>(options.progressInterval) };

        //Progress Divider
        auto progressDivider{ static_cast<uint64_t>(options.progressDivider) };

        winrt::Windows::Web::Http::HttpRequestMessage request{ winrt::Windows::Web::Http::HttpMethod::Get(), uri };
        Buffer buffer{ 8 * 1024 };
        HttpBufferContent content{ buffer };
        for (const auto& header : headers)
        {
            if (!request.Headers().TryAppendWithoutValidation(winrt::to_hstring(header.first), winrt::to_hstring(header.second.AsString())))
            {
                content.Headers().TryAppendWithoutValidation(winrt::to_hstring(header.first), winrt::to_hstring(header.second.AsString()));
            }
        }
        request.Content(content);

        co_await m_tasks.Add(jobId, ProcessDownloadRequestAsync(promise, request, filePath, jobId, progressInterval, progressDivider));
    }
    catch (const hresult_error& ex)
    {
        // "Failed to download file."
        promise.Reject(winrt::to_string(ex.message()).c_str());
    }
    m_tasks.Cancel(jobId);
}


winrt::fire_and_forget ReactNativeFs::uploadFiles(
  ReactNativeFsSpec_NativeUploadFileOptionsT options,
  ReactPromise<ReactNativeFsSpec_UploadResultT> promise
) noexcept
{
    auto jobId{ options.jobId };
    try
    {
        auto method = options.method.value_or("");

        winrt::Windows::Web::Http::HttpMethod httpMethod{ winrt::Windows::Web::Http::HttpMethod::Post() };
        if (method.compare("POST") != 0)
        {
            if (method.compare("PUT") == 0)
            {
                httpMethod = winrt::Windows::Web::Http::HttpMethod::Put();
            }
            else
            {
                promise.Reject("Invalid HTTP request: neither a POST nor a PUT request.");
                co_return;
            }
        }

        auto const& files{ options.files };
        uint64_t totalUploadSize = 0;
        for (const auto& fileInfo : files)
        {
            auto const& fileObj{ fileInfo.AsObject() };
            auto filePath{ fileObj["filepath"].AsString() };

            // Convert std::string to std::wstring
            std::wstring wFilePath = winrt::to_hstring(filePath).c_str();

            winrt::hstring directoryPath, fileName;
            splitPath(wFilePath, directoryPath, fileName);

            StorageFolder folder{ co_await StorageFolder::GetFolderFromPathAsync(directoryPath) };
            StorageFile file{ co_await folder.GetFileAsync(fileName) };
            auto fileProperties{ co_await file.GetBasicPropertiesAsync() };
            totalUploadSize += fileProperties.Size();
        }
        if (totalUploadSize <= 0)
        {
            promise.Reject("No files to upload");
            co_return;
        }

        co_await m_tasks.Add(jobId, ProcessUploadRequestAsync(promise, options, httpMethod, files, jobId, totalUploadSize));
    }
    catch (const hresult_error& ex)
    {
        // "Failed to upload file."
        promise.Reject(winrt::to_string(ex.message()).c_str());
    }
    m_tasks.Cancel(jobId);
}

void ReactNativeFs::touch(
  std::wstring filePath,
  ReactNativeFsSpec_TouchOptions&& options,
  ReactPromise<void>&& promise
) noexcept
try
{
    std::filesystem::path path(filePath);
    path.make_preferred();
    auto s_path{ path.c_str() };
    PCWSTR actual_path{ s_path };
    DWORD accessMode{ GENERIC_READ | GENERIC_WRITE };
    DWORD shareMode{ FILE_SHARE_WRITE };
    DWORD creationMode{ OPEN_EXISTING };

    std::unique_ptr<void, handle_closer> handle(safe_handle(CreateFile2(actual_path, accessMode, shareMode, creationMode, nullptr)));
    if (!handle)
    {
        promise.Reject("Failed to create handle for file to touch.");
        return;
    }

    touchTime mtime_64{ options.mtime.value_or(0) * 10000 + UNIX_EPOCH_IN_WINRT_INTERVAL };
    FILETIME mFileTime;
    mFileTime.dwLowDateTime = mtime_64.splitTime[0];
    mFileTime.dwHighDateTime = mtime_64.splitTime[1];

    /*
    * TODO: Prior to v2.39.0 the Windows implementation of touch() used to accept an additional argument,
    * "modifyCreationTime", which was not actually present in the TS definition of touch(). With changes
    * in v2.39.0, the Codegen and related typechecks captured that inconsistence, and for now I am just
    * commenting out this block, as if "modifyCreationTime" is not there. Perhaps, later, we should
    * re-wire this argument correctly.
    *
    if (modifyCreationTime)
    {
        touchTime ctime_64{ options.ctime.value_or(0) * 10000 + UNIX_EPOCH_IN_WINRT_INTERVAL };
        FILETIME cFileTime;
        cFileTime.dwLowDateTime = ctime_64.splitTime[0];
        cFileTime.dwHighDateTime = ctime_64.splitTime[1];

        if (SetFileTime(handle.get(), &cFileTime, nullptr, &mFileTime) == 0)
        {
            promise.Reject("Failed to set new creation time and modified time of file.");
        }
        else
        {
            promise.Resolve(winrt::to_string(s_path));
        }
    }
    else
    {
    */
        if (SetFileTime(handle.get(), nullptr, nullptr, &mFileTime) == 0)
        {
            promise.Reject("Failed to set new creation time and modified time of file.");
        }
        else
        {
            // TODO: It used to resolve a value, but it wasn't in TS definition... check later,
            // if we should wire it up with the return value on all systems, or just remove for good?
            promise.Resolve(/* winrt::to_string(s_path) */);
        }
    // }
}
catch (const hresult_error& ex)
{
    hresult result{ ex.code() };
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) // FileNotFoundException
    {
        promise.Reject("ENOENT: no such file.");
    }
    else
    {
        // "Failed to touch file."
        promise.Reject(winrt::to_string(ex.message()).c_str());
    }
}


void ReactNativeFs::splitPath(const std::wstring& filePath, winrt::hstring& directoryPath, winrt::hstring& fileName) noexcept
{
    std::filesystem::path path(filePath);
    path.make_preferred();

    directoryPath = path.has_parent_path() ? winrt::to_hstring(path.parent_path().c_str()) : L"";
    fileName = path.has_filename() ? winrt::to_hstring(path.filename().c_str()) : L"";
}

IAsyncAction ReactNativeFs::ProcessDownloadRequestAsync(
  ReactPromise<ReactNativeFsSpec_DownloadResultT>& promise,
  winrt::Windows::Web::Http::HttpRequestMessage request,
  std::wstring_view filePath,
  double jobId,
  int64_t progressInterval,
  int64_t progressDivider
) {
    try
    {
        HttpResponseMessage response = co_await m_httpClient.SendRequestAsync(request, HttpCompletionOption::ResponseHeadersRead);
        IReference<uint64_t> contentLength{ response.Content().Headers().ContentLength() };
        {
            JSValueObject headersMap;
            for (auto const& header : response.Headers())
            {
                headersMap[to_string(header.Key())] = to_string(header.Value());
            }

            emitDownloadBegin(
              JSValueObject{
                { "jobId", jobId },
                { "statusCode", (int)response.StatusCode() },
                { "contentLength", contentLength && contentLength.Type() == PropertyType::UInt64
                  ? JSValue(contentLength.Value())
                  : JSValue{nullptr} },
                { "headers", std::move(headersMap) },
            });
        }

        uint64_t totalRead{ 0 };

        std::filesystem::path fsFilePath{ filePath };

        StorageFolder storageFolder{ co_await StorageFolder::GetFolderFromPathAsync(fsFilePath.parent_path().wstring()) };
        StorageFile storageFile{ co_await storageFolder.CreateFileAsync(fsFilePath.filename().wstring(), CreationCollisionOption::ReplaceExisting) };
        IRandomAccessStream  stream{ co_await storageFile.OpenAsync(FileAccessMode::ReadWrite) };
        IOutputStream outputStream{ stream.GetOutputStreamAt(0) };

        auto contentStream = co_await response.Content().ReadAsInputStreamAsync();
        auto contentLengthForProgress = contentLength && contentLength.Type() == PropertyType::UInt64 ? contentLength.Value() : -1;

        Buffer buffer{ 8 * 1024 };
        uint32_t read = 0;
        int64_t initialProgressTime{ winrt::clock::now().time_since_epoch().count() / 10000 };
        int64_t currentProgressTime;
        uint64_t progressDividerUnsigned{ uint64_t(progressDivider) };

        for (;;)
        {
            buffer.Length(0);
            auto readBuffer = co_await contentStream.ReadAsync(buffer, buffer.Capacity(), InputStreamOptions::None);
            read = readBuffer.Length();
            if (readBuffer.Length() == 0)
            {
                break;
            }

            co_await outputStream.WriteAsync(readBuffer);
            totalRead += read;

            if (progressInterval > 0)
            {
                currentProgressTime = winrt::clock::now().time_since_epoch().count() / 10000;
                if(currentProgressTime - initialProgressTime >= progressInterval)
                {
                    m_context.CallJSFunction(L"RCTDeviceEventEmitter", L"emit", L"DownloadProgress",
                        JSValueObject{
                            { "jobId", jobId },
                            { "contentLength", contentLength && contentLength.Type() == PropertyType::UInt64
                              ? JSValue(contentLength.Value()) : JSValue{nullptr} },
                            { "bytesWritten", totalRead },
                        });
                    initialProgressTime = winrt::clock::now().time_since_epoch().count() / 10000;
                }
            }
            else if (progressDivider <= 0)
            {
                m_context.CallJSFunction(L"RCTDeviceEventEmitter", L"emit", L"DownloadProgress",
                    JSValueObject{
                        { "jobId", jobId },
                        { "contentLength", contentLength && contentLength.Type() == PropertyType::UInt64
                          ? JSValue(contentLength.Value()) : JSValue{nullptr} },
                        { "bytesWritten", totalRead },
                    });
            }
            else
            {
                if (totalRead * 100 / contentLengthForProgress >= progressDividerUnsigned ||
                    totalRead == contentLengthForProgress) {
                    m_context.CallJSFunction(L"RCTDeviceEventEmitter", L"emit", L"DownloadProgress",
                        JSValueObject{
                            { "jobId", jobId },
                            { "contentLength", contentLength && contentLength.Type() == PropertyType::UInt64
                              ? JSValue(contentLength.Value()) : JSValue{nullptr} },
                            { "bytesWritten", totalRead },
                        });
                }
            }
        }

        ReactNativeFsSpec_DownloadResultT result;
        result.jobId = jobId;
        result.statusCode = (int)response.StatusCode();
        result.bytesWritten = totalRead;

        promise.Resolve(result);
    }
    catch (winrt::hresult_canceled const& ex)
    {
        std::stringstream ss;
        ss << "CANCELLED: job '" << jobId << "' to file '" << to_string(filePath) << "'";
        promise.Reject(ReactError{ std::to_string(ex.code()), ss.str(), JSValueObject{} });
    }
    catch (const hresult_error& ex)
    {
        promise.Reject(winrt::to_string(ex.message()).c_str());
    }
}


IAsyncAction ReactNativeFs::ProcessUploadRequestAsync(
  ReactPromise<ReactNativeFsSpec_UploadResultT>& promise,
  ReactNativeFsSpec_NativeUploadFileOptionsT& options,
  winrt::Windows::Web::Http::HttpMethod httpMethod,
  JSValueArray const& files,
  double jobId,
  uint64_t totalUploadSize
) {
    try
    {
        auto guid = winrt::to_hstring(winrt::Windows::Foundation::GuidHelper::CreateNewGuid());
        std::wstring guidStr(guid.c_str());
        if (!guidStr.empty() && guidStr.size() > 2) {
          guidStr = guidStr.substr(1, guidStr.size() - 2); // remove first and last chars from {SOME_GUID}
        }
        auto boundary = L"----" + guidStr;

        auto uri = winrt::Windows::Foundation::Uri(winrt::to_hstring(options.toUrl));

        winrt::Windows::Web::Http::HttpRequestMessage requestMessage{ httpMethod, uri };
        winrt::Windows::Web::Http::HttpMultipartFormDataContent requestContent{ boundary };

        if (options.headers.has_value()) {
          auto const& headers{ options.headers.value().AsObject()};

          for (auto const& entry : headers)
          {
            if (!requestMessage.Headers().TryAppendWithoutValidation(winrt::to_hstring(entry.first), winrt::to_hstring(entry.second.AsString())))
            {
              requestContent.Headers().TryAppendWithoutValidation(winrt::to_hstring(entry.first), winrt::to_hstring(entry.second.AsString()));
            }
          }
        }

        if (options.fields.has_value()) {
          auto const& fields{ options.fields.value().AsObject()};
          for (auto const& kv : fields)
          {
            auto name = winrt::to_hstring(kv.first);
            auto value = winrt::to_hstring(kv.second.AsString());
            Windows::Web::Http::HttpStringContent part(value, Windows::Storage::Streams::UnicodeEncoding::Utf8);
            requestContent.Add(part, name);
          }
        }

        m_context.CallJSFunction(L"RCTDeviceEventEmitter", L"emit", L"UploadBegin",
            JSValueObject{
                { "jobId", jobId },
            });

        uint64_t totalUploaded{ 0 };

        for (const auto& fileInfo : files)
        {
            auto const& fileObj{ fileInfo.AsObject() };
            auto name{ winrt::to_hstring(fileObj["name"].AsString()) }; // name to be sent via http request
            auto filename{ winrt::to_hstring(fileObj["filename"].AsString()) }; // filename to be sent via http request
            auto filePath{ fileObj["filepath"].AsString()}; // accessing the file

            // Convert std::string to std::wstring
            std::wstring wFilePath = winrt::to_hstring(filePath).c_str();

            winrt::hstring directoryPath, fileName;
            splitPath(wFilePath, directoryPath, fileName);
            StorageFolder folder{ co_await StorageFolder::GetFolderFromPathAsync(directoryPath) };
            StorageFile file{ co_await folder.GetFileAsync(fileName) };
            auto properties{ co_await file.GetBasicPropertiesAsync() };

            HttpBufferContent entry{ co_await FileIO::ReadBufferAsync(file) };
            requestContent.Add(entry, name, filename);

            totalUploaded += properties.Size();
            m_context.CallJSFunction(L"RCTDeviceEventEmitter", L"emit", L"UploadProgress",
                JSValueObject{
                    { "jobId", jobId },
                    { "totalBytesExpectedToSend", totalUploadSize },   // The total number of bytes that will be sent to the server
                    { "totalBytesSent", totalUploaded },
                });
        }

        requestMessage.Content(requestContent);
        HttpResponseMessage response = co_await m_httpClient.SendRequestAsync(requestMessage, HttpCompletionOption::ResponseHeadersRead);

        auto statusCode{ std::to_string(int(response.StatusCode())) };
        auto resultHeaders{ winrt::to_string(response.Headers().ToString()) };
        auto resultContent{ winrt::to_string(co_await response.Content().ReadAsStringAsync()) };

        ReactNativeFsSpec_UploadResultT result;
        result.jobId = jobId;
        result.statusCode = std::stoi(statusCode);
        result.headers = resultHeaders;
        result.body = resultContent;

        promise.Resolve(result);
    }
    catch (winrt::hresult_canceled const& ex)
    {
        std::stringstream ss;
        ss << "CANCELLED: job '" << jobId << "' to file '" << "'";
        promise.Reject(ReactError{ std::to_string(ex.code()), ss.str(), JSValueObject{} });
    }
    catch (const hresult_error& ex)
    {
        promise.Reject(winrt::to_string(ex.message()).c_str());
    }
}

void ReactNativeFs::pickFile(
  ReactNativeFsSpec_PickFileOptionsT&& options,
  ::React::ReactPromise<std::vector<std::string>>&& promise
) noexcept
{
    m_context.UIDispatcher().Post([this, options = std::move(options), promise = std::move(promise)]() mutable {
        try
        {
            // read options
            std::string pickerType = options.pickerType;
            if (pickerType.compare("") == 0) pickerType = "multipleFiles"; // Default value

            std::vector<std::wstring> fileTypes;
            for (const auto& mimeType : options.fileExtensions)
            {
                fileTypes.push_back(std::wstring(winrt::to_hstring(mimeType.AsString())));
            }

            // folder picker
            if (pickerType == "folder")
            {
                FolderPicker picker;
                picker.SuggestedStartLocation(PickerLocationId::DocumentsLibrary);
                picker.FileTypeFilter().Append(L"*");
                try
                {
                    if (!TryInitializePickerWindow(picker))
                    {
                        promise.Reject("Failed to resolve the top-level window handle for the folder picker.");
                        return;
                    }
                }
                catch (const hresult_error& ex)
                {
                    promise.Reject(winrt::to_string(ex.message()).c_str());
                    return;
                }
                catch (...)
                {
                    promise.Reject("Failed to initialize the folder picker window.");
                    return;
                }

                picker.PickSingleFolderAsync().Completed([promise = std::move(promise)](IAsyncOperation<StorageFolder> const& operation, AsyncStatus const status) mutable {
                    try
                    {
                        if (status == AsyncStatus::Completed)
                        {
                            StorageFolder folder = operation.GetResults();
                            if (folder)
                            {
                                /*
                                * TODO: This was returned prior to v2.39.0,
                                * but it mismatches the TS specs, which expects it to resolve just to array of strings,
                                * thus.. this commented out, returning the array of paths, maybe revisit later.
                                JSValueArray result;
                                result.push_back(JSValueObject{
                                    {"name", winrt::to_string(folder.Name())},
                                    {"path", winrt::to_string(folder.Path())}
                                });
                                */
                                std::vector<std::string> result;
                                result.push_back(winrt::to_string(folder.Path()));
                                promise.Resolve(std::move(result));
                            }
                            else
                            {
                                promise.Reject("No folder was picked.");
                            }
                        }
                        else
                        {
                            promise.Reject("Folder picker operation was not completed.");
                        }
                    }
                    catch (const hresult_error& ex)
                    {
                        promise.Reject(winrt::to_string(ex.message()).c_str());
                    }
                });
            }

            // file picker
            else
            {
                FileOpenPicker picker;
                picker.ViewMode(PickerViewMode::Thumbnail);
                picker.SuggestedStartLocation(PickerLocationId::DocumentsLibrary);

                if (!fileTypes.empty())
                {
                    for (const auto& fileType : fileTypes)
                    {
                        picker.FileTypeFilter().Append(fileType);
                    }
                }
                else
                {
                    picker.FileTypeFilter().Append(L"*");
                }
                try
                {
                    if (!TryInitializePickerWindow(picker))
                    {
                        promise.Reject("Failed to resolve the top-level window handle for the file picker.");
                        return;
                    }
                }
                catch (const hresult_error& ex)
                {
                    promise.Reject(winrt::to_string(ex.message()).c_str());
                    return;
                }
                catch (...)
                {
                    promise.Reject("Failed to initialize the file picker window.");
                    return;
                }

                // single files
                if (pickerType == "singleFile")
                {
                    picker.PickSingleFileAsync().Completed([promise = std::move(promise)](IAsyncOperation<StorageFile> const& operation, AsyncStatus const status) mutable {
                        try
                        {
                            if (status == AsyncStatus::Completed)
                            {
                                StorageFile file = operation.GetResults();
                                if (file)
                                {
                                    std::vector<std::string> result;
                                    result.push_back(winrt::to_string(file.Path()));
                                    promise.Resolve(std::move(result));
                                }
                                else
                                {
                                    promise.Reject("No file was picked.");
                                }
                            }
                            else
                            {
                                promise.Reject("File picker operation was not completed.");
                            }
                        }
                        catch (const hresult_error& ex)
                        {
                            promise.Reject(winrt::to_string(ex.message()).c_str());
                        }
                    });
                }

                // multiple files
                else if (pickerType == "multipleFiles")
                {
                    picker.PickMultipleFilesAsync().Completed([promise = std::move(promise)](IAsyncOperation<IVectorView<StorageFile>> const& operation, AsyncStatus const status) mutable {
                        try
                        {
                            if (status == AsyncStatus::Completed)
                            {
                                auto files = operation.GetResults();
                                if (files.Size() > 0)
                                {
                                  std::vector<std::string> result;
                                  for (const auto& file : files)
                                  {
                                    result.push_back(winrt::to_string(file.Path()));
                                  }
                                  promise.Resolve(std::move(result));
                                }
                                else
                                {
                                    promise.Reject("No files were picked.");
                                }
                            }
                            else
                            {
                                promise.Reject("File picker operation was not completed.");
                            }
                        }
                        catch (const hresult_error& ex)
                        {
                            promise.Reject(winrt::to_string(ex.message()).c_str());
                        }
                    });
                }
                else
                {
                    promise.Reject("Invalid pickerType option.");
                }
            }
        }
        catch (const hresult_error& ex)
        {
            promise.Reject(winrt::to_string(ex.message()).c_str());
        }
    });
}

void ReactNativeFs::addListener(std::string eventName) noexcept
{
    // Keep: Required for RN built in Event Emitter Calls.
}

void ReactNativeFs::removeListeners(int count) noexcept
{
    // Keep: Required for RN built in Event Emitter Calls.
}

} // namespace winrt::ReactNativeFs
