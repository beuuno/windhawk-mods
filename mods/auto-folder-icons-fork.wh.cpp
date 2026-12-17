// ==WindhawkMod==
// @id              auto-folder-icons-fork
// @name            Automatic Folder Icons - Fork
// @description     Uses the icon of an .exe file inside the folder (prefer same name as the folder). Supports whitelist, blacklist and manual icons.
// @version         1.1.0
// @author          Sanekx Arcs
// @github          https://github.com/SanekxArcs
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lole32 -luuid -lshell32 -lshlwapi
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Automatic Folder Icons from EXE

Any local folder that contains an `.exe` file will automatically use that
executable's icon as the folder icon. No `desktop.ini`, no attributes and
no writing to the folder is required.

## Priority

1. **Manual icon** (highest priority)  
   If the folder is listed in "Manual folder icons", the specified file is used.
2. Looks for an `.exe` with the **same name** as the folder  
   (example: folder `Firefox` → `Firefox.exe`).
3. If not found, uses the **first valid `.exe`** inside the folder.
4. Falls back to the normal Windows folder icon.

## Whitelist + Blacklist

- **Whitelist**: Only folders (and their subfolders) listed here will receive
  automatic icons. If the whitelist is empty, automatic mode does nothing.
- **Blacklist**: Folders listed here (and their subfolders) are always
  excluded from automatic mode, even if they are inside a whitelisted folder.

Manual icons always work, regardless of whitelist/blacklist.

## Manual folder icons

You can force a specific icon for any folder by adding an entry:
- Folder path
- Icon file path (`.exe`, `.ico`, etc.)

## Notes

- Only local fixed and removable drives are supported.
- Network paths, reparse points, cloud placeholders and very long paths
  are skipped.
- Changes are detected within a couple of seconds while Explorer is in use.
- After enabling/disabling the mod you may need to press F5 or restart
  Explorer for all icons to refresh.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- preferSameName: true
  $name: Prefer .exe with the same name as the folder
  $description: >-
    When enabled, an executable that matches the folder name is preferred.
    When disabled, the first valid .exe found is used.
- whitelist:
  - - path: ""
      $name: Folder path
  $name: Whitelist
  $description: >-
    Folders (and their subfolders) that should receive automatic icons from .exe files.
    If empty, automatic mode does nothing.
- blacklist:
  - - path: ""
      $name: Folder path
  $name: Blacklist
  $description: >-
    Folders (and their subfolders) that should be excluded from automatic mode,
    even if they are inside a whitelisted folder.
- manualIcons:
  - - folder: ""
      $name: Folder path
    - icon: ""
      $name: Icon file path (.exe or .ico)
  $name: Manual folder icons
  $description: >-
    Force a specific icon for a folder. These entries have the highest priority
    and work even if the folder is not in the whitelist.
*/
// ==/WindhawkModSettings==

#include <windhawk_utils.h>
#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <thumbcache.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

constexpr size_t kMaxFolders = 256;
constexpr DWORD kPollMilliseconds = 2000;
constexpr ULONGLONG kCacheMilliseconds = 1000;
constexpr ULONGLONG kDriveCacheMilliseconds = 5000;
constexpr DWORD kIdleMilliseconds = 10000;
constexpr wchar_t kSeparator = L'\\';
constexpr SFGAOF kFolderMask = SFGAO_FOLDER | SFGAO_STREAM;
constexpr CLSID kThumbnailCacheClsid = {
    0x50ef4544, 0xac9f, 0x4a8e, {0xb2, 0x1b, 0x8a, 0x26, 0x18, 0x0d, 0xb1, 0x3f}};

struct IconState {
    std::wstring path;
    FILETIME modified{};
    DWORD size = 0;
    bool operator==(const IconState& other) const {
        return path == other.path && size == other.size &&
            CompareFileTime(&modified, &other.modified) == 0;
    }
};

struct CacheEntry {
    IconState icon;
    ULONGLONG checked = 0;
    ULONGLONG used = 0;
};

std::mutex g_cacheMutex;
std::unordered_map<std::wstring, CacheEntry> g_cache;
HANDLE g_stopEvent = nullptr;
HANDLE g_worker = nullptr;
std::atomic<bool> g_stopping = false;
std::atomic<bool> g_iconsReplaced = false;
std::atomic<bool> g_preferSameName = true;
thread_local bool g_resolving = false;
std::atomic<ULONGLONG> g_driveTypes[26];

// Whitelist / Blacklist
std::mutex g_listMutex;
std::unordered_set<std::wstring> g_whitelist;
std::unordered_set<std::wstring> g_blacklist;

// Manual icons: normalized folder path → icon path
std::unordered_map<std::wstring, std::wstring> g_manualIcons;

using GetUIObjectOfFunction = HRESULT(STDMETHODCALLTYPE*)(
    IShellFolder*, HWND, UINT, PCUITEMID_CHILD_ARRAY, REFIID, UINT*, void**);
using GetIconOfFunction = HRESULT(STDMETHODCALLTYPE*)(IShellIcon*, PCUITEMID_CHILD, UINT, int*);
using GetThumbnailFunction = HRESULT(STDMETHODCALLTYPE*)(
    IThumbnailCache*, IShellItem*, UINT, WTS_FLAGS, ISharedBitmap**,
    WTS_CACHEFLAGS*, WTS_THUMBNAILID*);
GetUIObjectOfFunction g_originalGetUIObjectOf = nullptr;
GetIconOfFunction g_originalGetIconOf = nullptr;
GetThumbnailFunction g_originalGetThumbnail = nullptr;

struct ResolutionGuard {
    ResolutionGuard() { g_resolving = true; }
    ~ResolutionGuard() { g_resolving = false; }
};

template <typename Interface>
class ComPointer {
public:
    Interface* pointer = nullptr;
    ComPointer() = default;
    ComPointer(const ComPointer&) = delete;
    ComPointer& operator=(const ComPointer&) = delete;
    ~ComPointer() {
        if (pointer) { pointer->Release(); }
    }
};

std::wstring NormalizePath(std::wstring path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
        path.pop_back();
    }
    for (auto& c : path) {
        c = towlower(c);
    }
    return path;
}

bool IsUnderPath(const std::wstring& folder, const std::wstring& base) {
    if (folder.size() < base.size()) return false;
    if (folder.compare(0, base.size(), base) != 0) return false;
    return folder.size() == base.size() || folder[base.size()] == L'\\';
}

void LoadLists() {
    std::unordered_set<std::wstring> newWhitelist;
    std::unordered_set<std::wstring> newBlacklist;
    std::unordered_map<std::wstring, std::wstring> newManual;

    // Whitelist
    for (int i = 0; ; ++i) {
        PCWSTR value = Wh_GetStringSetting(L"whitelist[%d].path", i);
        if (!value || !*value) {
            if (value) Wh_FreeStringSetting(value);
            break;
        }
        std::wstring line = value;
        Wh_FreeStringSetting(value);

        size_t first = line.find_first_not_of(L" \t");
        if (first == std::wstring::npos) continue;
        size_t last = line.find_last_not_of(L" \t");
        line = line.substr(first, last - first + 1);

        if (!line.empty()) {
            newWhitelist.insert(NormalizePath(std::move(line)));
        }
    }

    // Blacklist
    for (int i = 0; ; ++i) {
        PCWSTR value = Wh_GetStringSetting(L"blacklist[%d].path", i);
        if (!value || !*value) {
            if (value) Wh_FreeStringSetting(value);
            break;
        }
        std::wstring line = value;
        Wh_FreeStringSetting(value);

        size_t first = line.find_first_not_of(L" \t");
        if (first == std::wstring::npos) continue;
        size_t last = line.find_last_not_of(L" \t");
        line = line.substr(first, last - first + 1);

        if (!line.empty()) {
            newBlacklist.insert(NormalizePath(std::move(line)));
        }
    }

    // Manual icons
    for (int i = 0; ; ++i) {
        PCWSTR folderValue = Wh_GetStringSetting(L"manualIcons[%d].folder", i);
        if (!folderValue || !*folderValue) {
            if (folderValue) Wh_FreeStringSetting(folderValue);
            break;
        }
        PCWSTR iconValue = Wh_GetStringSetting(L"manualIcons[%d].icon", i);

        std::wstring folder = folderValue;
        std::wstring icon = iconValue ? iconValue : L"";

        Wh_FreeStringSetting(folderValue);
        if (iconValue) Wh_FreeStringSetting(iconValue);

        // Trim
        auto trim = [](std::wstring& s) {
            size_t first = s.find_first_not_of(L" \t");
            if (first == std::wstring::npos) { s.clear(); return; }
            size_t last = s.find_last_not_of(L" \t");
            s = s.substr(first, last - first + 1);
        };

        trim(folder);
        trim(icon);

        if (!folder.empty() && !icon.empty()) {
            newManual[NormalizePath(std::move(folder))] = icon; // keep original case for the icon path
        }
    }

    std::lock_guard lock(g_listMutex);
    g_whitelist = std::move(newWhitelist);
    g_blacklist = std::move(newBlacklist);
    g_manualIcons = std::move(newManual);
}

bool IsWhitelisted(const std::wstring& folder) {
    std::wstring normalized = NormalizePath(folder);
    std::lock_guard lock(g_listMutex);

    if (g_whitelist.empty()) return false;

    for (const auto& entry : g_whitelist) {
        if (IsUnderPath(normalized, entry)) return true;
    }
    return false;
}

bool IsBlacklisted(const std::wstring& folder) {
    std::wstring normalized = NormalizePath(folder);
    std::lock_guard lock(g_listMutex);

    for (const auto& entry : g_blacklist) {
        if (IsUnderPath(normalized, entry)) return true;
    }
    return false;
}

// Returns the manual icon path if this folder has one, otherwise empty
std::wstring GetManualIcon(const std::wstring& folder) {
    std::wstring normalized = NormalizePath(folder);
    std::lock_guard lock(g_listMutex);

    auto it = g_manualIcons.find(normalized);
    if (it != g_manualIcons.end()) {
        return it->second;
    }
    return {};
}

bool IsSupportedPath(const std::wstring& path) {
    return path.size() >= 3 && path.size() + 12 < MAX_PATH &&
        path[1] == L':' && path[2] == kSeparator;
}

bool IsSupportedDrive(wchar_t letter) {
    unsigned index = (letter | 0x20) - L'a';
    if (index >= ARRAYSIZE(g_driveTypes)) return false;
    ULONGLONG now = GetTickCount64();
    ULONGLONG cached = g_driveTypes[index].load(std::memory_order_relaxed);
    UINT drive = 0;
    if ((cached & 0xFF) && now - (cached >> 8) < kDriveCacheMilliseconds) {
        drive = static_cast<UINT>(cached & 0xFF) - 1;
    } else {
        wchar_t root[] = {letter, L':', kSeparator, 0};
        drive = GetDriveTypeW(root);
        g_driveTypes[index].store((now << 8) | (drive + 1), std::memory_order_relaxed);
    }
    return drive == DRIVE_FIXED || drive == DRIVE_REMOVABLE;
}

bool IsSupportedFolder(const std::wstring& path) {
    if (!IsSupportedPath(path) || !IsSupportedDrive(path[0])) return false;

    // Manual icons always allowed
    if (!GetManualIcon(path).empty()) {
        // still check basic attributes
    } else {
        // Automatic mode requires whitelist and not blacklist
        if (!IsWhitelisted(path)) return false;
        if (IsBlacklisted(path)) return false;
    }

    DWORD attributes = GetFileAttributesW(path.c_str());
    constexpr DWORD excluded = FILE_ATTRIBUTE_REPARSE_POINT |
        FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;
    return attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & excluded);
}

bool HasIcon(const std::wstring& path) {
    HICON smallIcon = nullptr;
    UINT count = ExtractIconExW(path.c_str(), 0, nullptr, &smallIcon, 1);
    if (count > 0 && smallIcon) {
        DestroyIcon(smallIcon);
        return true;
    }
    return false;
}

IconState ProbeIcon(const std::wstring& folder, const IconState* previous = nullptr) {
    // 1. Manual icon has highest priority
    std::wstring manualPath = GetManualIcon(folder);
    if (!manualPath.empty()) {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (GetFileAttributesExW(manualPath.c_str(), GetFileExInfoStandard, &data) &&
            !(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            HasIcon(manualPath)) {

            IconState state{manualPath, data.ftLastWriteTime, data.nFileSizeLow};
            if (previous && state == *previous) {
                return state;
            }
            return state;
        }
        // Manual icon invalid → fall through to automatic
    }

    // 2. Automatic search for .exe
    std::wstring searchPath = folder;
    if (searchPath.back() != kSeparator) {
        searchPath += kSeparator;
    }
    searchPath += L"*.exe";

    WIN32_FIND_DATAW findData{};
    HANDLE find = FindFirstFileW(searchPath.c_str(), &findData);
    if (find == INVALID_HANDLE_VALUE) {
        return {};
    }

    std::wstring preferredName;
    if (g_preferSameName) {
        size_t pos = folder.find_last_of(L"\\/");
        preferredName = (pos == std::wstring::npos) ? folder : folder.substr(pos + 1);
        preferredName += L".exe";
    }

    IconState preferred;
    IconState firstValid;

    do {
        if (findData.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                                         FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)) {
            continue;
        }

        std::wstring fullPath = folder;
        if (fullPath.back() != kSeparator) {
            fullPath += kSeparator;
        }
        fullPath += findData.cFileName;

        if (fullPath.size() >= MAX_PATH) continue;

        IconState state{fullPath, findData.ftLastWriteTime, findData.nFileSizeLow};

        if (previous && state == *previous) {
            FindClose(find);
            return state;
        }

        if (!HasIcon(fullPath)) continue;

        if (g_preferSameName && preferred.path.empty()) {
            if (_wcsicmp(findData.cFileName, preferredName.c_str()) == 0) {
                preferred = state;
                break;
            }
        }

        if (firstValid.path.empty()) {
            firstValid = state;
        }
    } while (FindNextFileW(find, &findData));

    FindClose(find);

    if (!preferred.path.empty()) return preferred;
    return firstValid;
}

void NotifyFolder(const std::wstring& folder, const IconState& oldIcon,
                  const IconState& newIcon) {
    if (!oldIcon.path.empty()) {
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, oldIcon.path.c_str(), nullptr);
    }
    if (!newIcon.path.empty() && newIcon.path != oldIcon.path) {
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, newIcon.path.c_str(), nullptr);
    }
    SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, folder.c_str(), nullptr);
    std::wstring parent = folder;
    if (PathRemoveFileSpecW(parent.data())) {
        parent.resize(wcslen(parent.c_str()));
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, parent.c_str(), nullptr);
    }
}

IconState FindIcon(const std::wstring& folder) {
    if (g_stopping || !IsSupportedPath(folder)) return {};
    ULONGLONG now = GetTickCount64();
    IconState previous;
    {
        std::lock_guard lock(g_cacheMutex);
        auto found = g_cache.find(folder);
        if (found != g_cache.end()) {
            found->second.used = now;
            if (now - found->second.checked < kCacheMilliseconds) return found->second.icon;
            previous = found->second.icon;
        }
    }
    bool supported = IsSupportedFolder(folder);
    IconState icon = supported ? ProbeIcon(folder, &previous) : IconState{};
    bool changed = false;
    {
        std::lock_guard lock(g_cacheMutex);
        auto found = g_cache.find(folder);
        if (found != g_cache.end()) {
            if (found->second.checked > now) return found->second.icon;
            previous = found->second.icon;
            changed = !(previous == icon);
            found->second = {icon, now, now};
        } else if (supported) {
            if (g_cache.size() >= kMaxFolders) {
                auto oldest = std::min_element(g_cache.begin(), g_cache.end(),
                    [](const auto& left, const auto& right) {
                        return left.second.used < right.second.used;
                    });
                g_cache.erase(oldest);
            }
            g_cache.emplace(folder, CacheEntry{icon, now, now});
        }
    }
    if (!icon.path.empty()) g_iconsReplaced = true;
    if (changed) NotifyFolder(folder, previous, icon);
    return icon;
}

bool IsFolderItem(IShellFolder* folder, PCUITEMID_CHILD child) {
    SFGAOF attributes = kFolderMask;
    return child && SUCCEEDED(folder->GetAttributesOf(1, &child, &attributes)) &&
        (attributes & kFolderMask) == SFGAO_FOLDER;
}

std::wstring ChildPath(IShellFolder* folder, PCUITEMID_CHILD child) {
    STRRET name{};
    wchar_t path[MAX_PATH]{};
    if (!child || FAILED(folder->GetDisplayNameOf(child, SHGDN_FORPARSING, &name)) ||
        FAILED(StrRetToBufW(&name, child, path, ARRAYSIZE(path)))) return {};
    return path;
}

IconState ItemIcon(IShellItem* item) {
    SFGAOF attributes = 0;
    if (!item || FAILED(item->GetAttributes(kFolderMask, &attributes)) ||
        (attributes & kFolderMask) != SFGAO_FOLDER) return {};
    PWSTR path = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return {};
    std::wstring folder;
    try { folder = path; }
    catch (...) {
        CoTaskMemFree(path);
        throw;
    }
    CoTaskMemFree(path);
    return FindIcon(folder);
}

HRESULT MakeExtractor(const IconState& icon, REFIID requested, void** result) {
    ComPointer<IDefaultExtractIconInit> initializer;
    HRESULT status = SHCreateDefaultExtractIcon(IID_PPV_ARGS(&initializer.pointer));
    if (FAILED(status)) return status;
    status = initializer.pointer->SetFlags(GIL_PERINSTANCE | GIL_DONTCACHE);
    if (SUCCEEDED(status)) status = initializer.pointer->SetNormalIcon(icon.path.c_str(), 0);
    if (SUCCEEDED(status)) status = initializer.pointer->SetOpenIcon(icon.path.c_str(), 0);
    return SUCCEEDED(status) ? initializer.pointer->QueryInterface(requested, result) : status;
}

HRESULT STDMETHODCALLTYPE GetUIObjectOfHook(
    IShellFolder* self, HWND owner, UINT count, PCUITEMID_CHILD_ARRAY children,
    REFIID requested, UINT* reserved, void** result) {
    if (!g_stopping && !g_resolving && count == 1 && children && result &&
        (requested == IID_IExtractIconW || requested == IID_IExtractIconA)) {
        ResolutionGuard guard;
        try {
            if (IsFolderItem(self, children[0])) {
                IconState icon = FindIcon(ChildPath(self, children[0]));
                if (!icon.path.empty() &&
                    SUCCEEDED(MakeExtractor(icon, requested, result))) return S_OK;
            }
        } catch (...) { Wh_Log(L"Icon extractor lookup failed; using the original icon"); }
    }
    return g_originalGetUIObjectOf(self, owner, count, children, requested, reserved, result);
}

HRESULT STDMETHODCALLTYPE GetIconOfHook(
    IShellIcon* self, PCUITEMID_CHILD child, UINT flags, int* result) {
    if (!g_stopping && !g_resolving && child && result) {
        ResolutionGuard guard;
        try {
            ComPointer<IShellFolder> folder;
            if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&folder.pointer))) &&
                IsFolderItem(folder.pointer, child)) {
                IconState icon = FindIcon(ChildPath(folder.pointer, child));
                if (!icon.path.empty()) {
                    int index = Shell_GetCachedImageIndexW(icon.path.c_str(), 0, 0);
                    if (index >= 0) {
                        *result = index;
                        return S_OK;
                    }
                    SHFILEINFOW information{};
                    if (SHGetFileInfoW(icon.path.c_str(), 0, &information,
                                      sizeof(information), SHGFI_SYSICONINDEX)) {
                        *result = information.iIcon;
                        return S_OK;
                    }
                }
            }
        } catch (...) { Wh_Log(L"Icon index lookup failed; using the original icon"); }
    }
    return g_originalGetIconOf(self, child, flags, result);
}

HRESULT STDMETHODCALLTYPE GetThumbnailHook(
    IThumbnailCache* self, IShellItem* item, UINT size, WTS_FLAGS flags,
    ISharedBitmap** thumbnail, WTS_CACHEFLAGS* cacheFlags, WTS_THUMBNAILID* thumbnailId) {
    if (!g_stopping && !g_resolving) {
        ResolutionGuard guard;
        try {
            if (!ItemIcon(item).path.empty()) {
                if (thumbnail) *thumbnail = nullptr;
                if (cacheFlags) *cacheFlags = static_cast<WTS_CACHEFLAGS>(0);
                if (thumbnailId) *thumbnailId = {};
                return WTS_E_FAILEDEXTRACTION;
            }
        } catch (...) { Wh_Log(L"Thumbnail lookup failed; using the original thumbnail"); }
    }
    return g_originalGetThumbnail(self, item, size, flags, thumbnail, cacheFlags, thumbnailId);
}

bool IsExplorerInForeground() {
    DWORD process = 0;
    HWND window = GetForegroundWindow();
    return window && GetWindowThreadProcessId(window, &process) &&
        process == GetCurrentProcessId();
}

bool IsUserIdle() {
    LASTINPUTINFO input{sizeof(input)};
    return GetLastInputInfo(&input) && GetTickCount() - input.dwTime > kIdleMilliseconds;
}

void PollFolders() {
    if (!IsExplorerInForeground() || IsUserIdle()) return;
    std::vector<std::pair<std::wstring, CacheEntry>> snapshot;
    {
        std::lock_guard lock(g_cacheMutex);
        snapshot.assign(g_cache.begin(), g_cache.end());
    }
    for (const auto& [folder, entry] : snapshot) {
        if (g_stopping) break;
        ULONGLONG started = GetTickCount64();
        IconState icon = ProbeIcon(folder, &entry.icon);
        bool changed = false;
        {
            std::lock_guard lock(g_cacheMutex);
            auto found = g_cache.find(folder);
            if (found == g_cache.end() || found->second.checked != entry.checked) continue;
            changed = !(found->second.icon == icon);
            found->second.icon = icon;
            found->second.checked = started;
        }
        if (!icon.path.empty()) g_iconsReplaced = true;
        if (changed) NotifyFolder(folder, entry.icon, icon);
    }
}

DWORD WINAPI WatchFolders(void*) {
    HRESULT status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(status)) {
        Wh_Log(L"Background COM initialization failed");
        return 1;
    }
    while (WaitForSingleObject(g_stopEvent, kPollMilliseconds) == WAIT_TIMEOUT) {
        try { PollFolders(); }
        catch (...) { Wh_Log(L"Folder polling failed; retrying next cycle"); }
    }
    CoUninitialize();
    return 0;
}

bool IsProcessJustStarted() {
    FILETIME created{}, exited{}, kernel{}, user{}, now{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        return false;
    }
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER start{}, current{};
    start.LowPart = created.dwLowDateTime;
    start.HighPart = created.dwHighDateTime;
    current.LowPart = now.dwLowDateTime;
    current.HighPart = now.dwHighDateTime;
    constexpr ULONGLONG tenSeconds = 10ULL * 10000000ULL;
    return current.QuadPart - start.QuadPart < tenSeconds;
}

template <typename Prototype>
bool InstallHook(void* target, PCWSTR expectedModule, Prototype* hook, Prototype** original) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<PCWSTR>(target), &module) ||
        module != GetModuleHandleW(expectedModule)) {
        Wh_Log(L"A shell method is not inside %s; it was not hooked", expectedModule);
        return false;
    }
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<PCWSTR>(target), &module)) return false;
    return WindhawkUtils::SetFunctionHook(reinterpret_cast<Prototype*>(target), hook, original);
}

bool InitializeHooks() {
    wchar_t windowsPath[MAX_PATH]{};
    if (!GetWindowsDirectoryW(windowsPath, ARRAYSIZE(windowsPath))) return false;
    PIDLIST_ABSOLUTE windowsId = nullptr;
    HRESULT status = SHParseDisplayName(windowsPath, nullptr, &windowsId, 0, nullptr);
    if (FAILED(status)) return false;
    ComPointer<IShellFolder> desktop;
    ComPointer<IShellFolder> folder;
    status = SHGetDesktopFolder(&desktop.pointer);
    if (SUCCEEDED(status)) {
        status = desktop.pointer->BindToObject(windowsId, nullptr, IID_PPV_ARGS(&folder.pointer));
    }
    CoTaskMemFree(windowsId);
    if (FAILED(status)) return false;
    ComPointer<IShellIcon> shellIcon;
    status = folder.pointer->QueryInterface(IID_PPV_ARGS(&shellIcon.pointer));
    if (FAILED(status)) return false;
    void** folderTable = *reinterpret_cast<void***>(folder.pointer);
    void** iconTable = *reinterpret_cast<void***>(shellIcon.pointer);
    constexpr PCWSTR folderModule = L"windows.storage.dll";
    if (!InstallHook(folderTable[10], folderModule, GetUIObjectOfHook,
                     &g_originalGetUIObjectOf) ||
        !InstallHook(iconTable[3], folderModule, GetIconOfHook,
                     &g_originalGetIconOf)) return false;
    ComPointer<IThumbnailCache> thumbnailCache;
    status = CoCreateInstance(kThumbnailCacheClsid, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&thumbnailCache.pointer));
    if (FAILED(status)) return false;
    void** thumbnailTable = *reinterpret_cast<void***>(thumbnailCache.pointer);
    return InstallHook(thumbnailTable[3], L"thumbcache.dll", GetThumbnailHook,
                       &g_originalGetThumbnail);
}

void StopWorker() {
    g_stopping = true;
    if (g_stopEvent) SetEvent(g_stopEvent);
    if (g_worker) {
        WaitForSingleObject(g_worker, INFINITE);
        CloseHandle(g_worker);
        g_worker = nullptr;
    }
    if (g_stopEvent) {
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }
}

}

BOOL Wh_ModInit() {
    g_preferSameName = Wh_GetIntSetting(L"preferSameName") != 0;
    LoadLists();

    HRESULT status = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(status) && status != RPC_E_CHANGED_MODE) return FALSE;
    bool initialized = false;
    try { initialized = InitializeHooks(); }
    catch (...) { Wh_Log(L"COM hook initialization failed"); }
    if (SUCCEEDED(status)) CoUninitialize();
    if (!initialized) {
        Wh_Log(L"Required shell hooks unavailable; mod was not enabled");
        return FALSE;
    }
    g_stopping = false;
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_stopEvent) g_worker = CreateThread(nullptr, 0, WatchFolders, nullptr, 0, nullptr);
    if (!g_worker) {
        StopWorker();
        return FALSE;
    }
    return TRUE;
}

void Wh_ModAfterInit() {
    if (!IsProcessJustStarted()) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
}

void Wh_ModSettingsChanged() {
    g_preferSameName = Wh_GetIntSetting(L"preferSameName") != 0;
    LoadLists();

    {
        std::lock_guard lock(g_cacheMutex);
        for (auto& [folder, entry] : g_cache) entry.checked = 0;
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

void Wh_ModBeforeUninit() { StopWorker(); }

void Wh_ModUninit() {
    StopWorker();
    if (g_iconsReplaced) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
}
