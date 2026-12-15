#include "HostInternal.h"
#include <userenv.h>
#include <shellapi.h>
#include "Transfer.h"
#include "TransferInternal.h"
#include "I18n.h"
#include "WinFs.h"
#include <objbase.h>
#include <shlobj.h>
#include <wtsapi32.h>
#include <algorithm>
#include <chrono>
#include <cwctype>

namespace tv {
namespace {

// Returns: 1 = LocalSystem, 0 = normal user, -1 = error.
int queryLocalSystemProcess() {
    static const int cached = []() -> int {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return -1;
        DWORD needed = 0;
        GetTokenInformation(tok, TokenUser, nullptr, 0, &needed);
        int state = -1;
        if (needed > 0) {
            std::vector<BYTE> buf(needed);
            if (GetTokenInformation(tok, TokenUser, buf.data(), needed, &needed)) {
                auto* user = reinterpret_cast<TOKEN_USER*>(buf.data());
                state = IsWellKnownSid(user->User.Sid, WinLocalSystemSid) ? 1 : 0;
            }
        }
        CloseHandle(tok);
        return state;
    }();
    return cached;
}

bool isLocalSystemProcess(bool& out, std::string* err = nullptr) {
    int state = queryLocalSystemProcess();
    if (state < 0) {
        if (err) *err = "Could not determine process identity.";
        return false;
    }
    out = (state == 1);
    return true;
}

HANDLE querySessionUserToken() {
    DWORD sessionId = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &sessionId))
        sessionId = WTSGetActiveConsoleSessionId();
    if (sessionId == 0xFFFFFFFF) return nullptr;
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken)) return nullptr;
    return userToken;
}

bool knownFolder(REFKNOWNFOLDERID id, std::wstring& out, std::string* err = nullptr) {
    bool isSys = false;
    if (!isLocalSystemProcess(isSys, err)) return false;
    HANDLE userToken = querySessionUserToken();
    if (isSys && !userToken) {
        if (err) *err = "Could not resolve session user folder";
        return false;
    }

    PWSTR p = nullptr;
    HRESULT hr = SHGetKnownFolderPath(id, 0, userToken, &p);
    if (FAILED(hr) && userToken && !isSys)
        hr = SHGetKnownFolderPath(id, 0, nullptr, &p);
    if (userToken) CloseHandle(userToken);
    if (FAILED(hr) || !p) {
        if (err) *err = "Could not resolve destination folder";
        return false;
    }
    out.assign(p);
    CoTaskMemFree(p);
    return true;
}

} // namespace

namespace transfer_detail {

SessionUserImpersonation::SessionUserImpersonation(bool requireInService) {
    bool isSys = false;
    if (!isLocalSystemProcess(isSys, &error)) {
        ok = false;
        return;
    }
    if (!isSys) return;
    HANDLE tok = querySessionUserToken();
    if (!tok) {
        ok = false;
        if (requireInService) error = "Active user session unavailable for clipboard file access.";
        return;
    }
    impersonating = ImpersonateLoggedOnUser(tok) != FALSE;
    CloseHandle(tok);
    if (!impersonating) {
        ok = false;
        if (requireInService) error = "Failed to impersonate session user.";
    }
}

SessionUserImpersonation::~SessionUserImpersonation() {
    if (impersonating && !RevertToSelf()) {
        __fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
}

bool clipboardTempDir(std::wstring& out, std::string* err) {
    bool isSys = false;
    if (!isLocalSystemProcess(isSys, err)) return false;
    std::wstring base;
    if (isSys) {
        // Require a resolved user temp directory in service mode.
        if (!knownFolder(FOLDERID_LocalAppData, base, err)) return false;
        out = fs::join(fs::join(base, L"Temp"), L"TailRemoteClipboard");
        return true;
    }
    if (knownFolder(FOLDERID_LocalAppData, base)) {
        out = fs::join(fs::join(base, L"Temp"), L"TailRemoteClipboard");
        return true;
    }
    out = fs::join(fs::tempDirectory(), L"TailRemoteClipboard");
    return true;
}

bool isReparsePoint(const std::wstring& p) {
    DWORD attrs = GetFileAttributesW(p.c_str());
    return attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

std::string randomToken() {
    GUID g{};
    CoCreateGuid(&g);
    wchar_t buf[40]{};
    StringFromGUID2(g, buf, 40);
    std::string out;
    for (auto c : std::wstring_view(buf).substr(1, 36)) out.push_back(static_cast<char>(c));
    return out;
}

} // namespace transfer_detail

using namespace transfer_detail;

namespace {

void cleanupStaleClipboardTempFilesInDir(const std::wstring& dir) {
    if (!fs::exists(dir) || isReparsePoint(dir)) return;
    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    const uint64_t now100ns = (static_cast<uint64_t>(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
    constexpr uint64_t kMaxAge100ns = 24ULL * 3600ULL * 10'000'000ULL;
    fs::forEachDirEntry(dir, [&](const fs::DirEntry& entry) {
        if (entry.isReparsePoint() || (!entry.isRegularFile() && !entry.isDirectory())) return;
        const uint64_t mtime100ns = (static_cast<uint64_t>(entry.lastWriteTime.dwHighDateTime) << 32) |
                                    entry.lastWriteTime.dwLowDateTime;
        if (now100ns > mtime100ns && (now100ns - mtime100ns) > kMaxAge100ns) {
            if (entry.isDirectory()) {
                fs::removeAll(entry.path);
            } else {
                fs::removePath(entry.path);
            }
        }
    });
}

void cleanupStaleClipboardTempFiles() {
    std::wstring dir;
    if (!clipboardTempDir(dir)) return;
    SessionUserImpersonation impersonate(/*requireInService=*/false);
    if (!impersonate.ok) return;
    cleanupStaleClipboardTempFilesInDir(dir);
}

std::wstring sanitizeFilename(const std::string& raw) {
    auto decoded = i18n::toWide(transfer_path::percentDecodeLenient(raw));
    // Extract leaf component after any '/' or '\\'
    auto pos = decoded.find_last_of(L"/\\");
    if (pos != std::wstring::npos) decoded = decoded.substr(pos + 1);
    for (auto& ch : decoded) {
        if (ch < 32 || wcschr(L"<>:\"/\\|?*", ch) != nullptr) ch = L'_';
    }
    while (!decoded.empty() && (decoded.front() == L' ' || decoded.front() == L'\t')) decoded.erase(decoded.begin());
    while (!decoded.empty() && (decoded.back() == L' ' || decoded.back() == L'\t' || decoded.back() == L'.')) decoded.pop_back();
    if (decoded.empty() || decoded == L"." || decoded == L"..") {
        auto secs = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        return L"file-" + std::to_wstring(secs);
    }
    if (transfer_path::isWindowsReservedDeviceName(i18n::toUtf8(decoded))) {
        decoded.insert(decoded.begin(), L'_');
    }
    return decoded;
}

bool ensureSafeSubdirectories(const std::wstring& rootDir, const std::vector<std::string>& dirSegments,
                              std::wstring& outDir, std::string* err) {
    std::wstring cur = rootDir;
    for (const auto& seg : dirSegments) {
        cur = fs::join(cur, i18n::toWide(seg));
        DWORD attrs = GetFileAttributesW(cur.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            if (!CreateDirectoryW(cur.c_str(), nullptr)) {
                const DWORD createErr = GetLastError();
                if (createErr != ERROR_ALREADY_EXISTS) {
                    if (err) *err = "Could not create destination subdirectory";
                    return false;
                }
            }
            attrs = GetFileAttributesW(cur.c_str());
        }
        if (attrs == INVALID_FILE_ATTRIBUTES ||
            (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            if (err) *err = "Invalid destination directory";
            return false;
        }
    }
    outDir = std::move(cur);
    return true;
}

bool createExclusiveFile(const std::wstring& dir, const std::wstring& filename,
                         Transfer::UploadFile& out, std::string* err) {
    auto tryCreate = [](const std::wstring& candidate) -> HANDLE {
        return CreateFileW(
            candidate.c_str(),
            GENERIC_WRITE | DELETE,
            FILE_SHARE_READ,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
    };
    auto fail = [&]() {
        if (err) *err = "Could not create destination file";
        return false;
    };
    auto candidate = fs::join(dir, filename);
    HANDLE h = tryCreate(candidate);
    if (h != INVALID_HANDLE_VALUE) { out = {h, std::move(candidate)}; return true; }
    if (GetLastError() != ERROR_FILE_EXISTS) return fail();

    auto stem = fs::stem(candidate);
    auto ext = fs::extension(candidate);
    for (int i = 1; i <= 999; ++i) {
        auto next = fs::join(dir, stem + L" (" + std::to_wstring(i) + L")" + ext);
        h = tryCreate(next);
        if (h != INVALID_HANDLE_VALUE) { out = {h, std::move(next)}; return true; }
        if (GetLastError() != ERROR_FILE_EXISTS) return fail();
    }
    auto fallback = fs::join(dir, i18n::toWide(randomToken()) + L"-" + filename);
    h = tryCreate(fallback);
    if (h == INVALID_HANDLE_VALUE) return fail();
    out = {h, std::move(fallback)};
    return true;
}

bool hasWinParentTraversal(const std::wstring& path) {
    size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && (path[i] == L'\\' || path[i] == L'/')) ++i;
        size_t start = i;
        while (i < path.size() && path[i] != L'\\' && path[i] != L'/') ++i;
        if (i > start && (i - start) == 2 && path[start] == L'.' && path[start + 1] == L'.') {
            return true;
        }
    }
    return false;
}

std::wstring lowercasePath(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}

bool canonicalizeRealDirectory(const std::wstring& raw, std::wstring& outCanonical) {
    if (raw.size() < 3) return false;
    const wchar_t drive = raw[0];
    if (!((drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z')) || raw[1] != L':' ||
        (raw[2] != L'\\' && raw[2] != L'/')) {
        return false;
    }
    if (hasWinParentTraversal(raw)) return false;

    HANDLE h = CreateFileW(
        raw.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL gotInfo = GetFileInformationByHandle(h, &info);
    if (!gotInfo || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(h);
        return false;
    }

    wchar_t finalBuf[MAX_PATH * 4]{};
    const DWORD len = GetFinalPathNameByHandleW(h, finalBuf, static_cast<DWORD>(std::size(finalBuf)), FILE_NAME_NORMALIZED);
    CloseHandle(h);
    if (len == 0 || len >= std::size(finalBuf)) return false;

    std::wstring canon(finalBuf, len);
    if (canon.rfind(L"\\\\?\\", 0) == 0) canon.erase(0, 4);
    while (canon.size() > 3 && canon.back() == L'\\') canon.pop_back();
    outCanonical = std::move(canon);
    return true;
}

} // namespace

Transfer::Transfer(const std::wstring& fixtureDirectory)
    : fixtureDirectory_(fixtureDirectory), lastSeq_(GetClipboardSequenceNumber()) {
    if (!fixtureDirectory_.empty()) {
        downloads_.emplace_back("known", DownloadEntry{fs::join(fixtureDirectory_, L"文件 café.png"), "文件 café.png"});
    } else cleanupStaleClipboardTempFiles();
}

// 文件管理器只接受当前用户可访问的本地目录。测试主机限定在隔离目录。
bool Transfer::selectedDirectory(const std::string& path, std::wstring& directory) const {
    auto raw = i18n::toWide(path);
    if (raw.size() < 3 || raw.size() > 1024 || raw[1] != L':' || raw[2] != L'\\' ||
        !fs::isDriveLetter(raw[0]) || i18n::toUtf8(raw) != path) return false;
    std::wstring current = raw.substr(0, 3);
    const auto drive = GetDriveTypeW(current.c_str());
    if (drive != DRIVE_FIXED && drive != DRIVE_REMOVABLE) return false;
    if (raw.size() > 3 && raw.back() == L'\\') raw.pop_back();
    if (!fixtureDirectory_.empty() && lowercasePath(raw) != lowercasePath(fixtureDirectory_) &&
        !fs::isPathWithinRoot(raw, fixtureDirectory_)) return false;
    if (raw.size() > 3) {
        auto segments = transfer_path::parseSafeRelativePath(i18n::toUtf8(raw.substr(3)), false);
        if (!segments) return false;
        for (const auto& segment : *segments) {
            current = fs::join(current, i18n::toWide(segment));
            if (isReparsePoint(current)) return false;
        }
    }
    return canonicalizeRealDirectory(current, directory) && lowercasePath(current) == lowercasePath(directory);
}

bool Transfer::createSelectedFile(const std::string& directory, const std::string& filename,
                                  UploadFile& out, std::string& error, int& status) const {
    SessionUserImpersonation user;
    auto path = transfer_path::percentDecodeStrict(directory);
    auto leaf = transfer_path::percentDecodeStrict(filename);
    std::wstring base;
    if (!user.ok || !path || !leaf || !transfer_path::isValidWindowsSegment(*leaf) ||
        i18n::toUtf8(i18n::toWide(*leaf)) != *leaf || !selectedDirectory(*path, base)) {
        status = 403;
        error = "目标文件夹不可用或文件名无效";
        return false;
    }
    if (!createExclusiveFile(base, i18n::toWide(*leaf), out, &error)) return false;
    out.relativePath = i18n::toUtf8(fs::filename(out.path));
    return true;
}

void Transfer::fileManager(const http::Request& request, http::Response& response) const {
    using namespace host_detail;
    const bool listing = request.path == "/api/files/list";
    const auto path = request.get_param_value("path");
    const auto name = request.get_param_value("name");
    auto doc = MutJsonDoc::object();
    auto root = doc.root();
    std::wstring downloads = fixtureDirectory_, desktop, documents;
    if (listing && path.empty() && fixtureDirectory_.empty()) {
        knownFolder(FOLDERID_Downloads, downloads);
        knownFolder(FOLDERID_Desktop, desktop);
        knownFolder(FOLDERID_Documents, documents);
    }
    SessionUserImpersonation user;
    if (!user.ok) return replyError(response, "当前没有可用的登录用户", 403);
    if (listing && path.empty()) {
        auto roots = root.addArr("entries");
        auto add = [&](const std::string& label, const std::wstring& location) {
            std::wstring canonical;
            if (!location.empty() && selectedDirectory(i18n::toUtf8(location), canonical))
                roots.pushObj().set("name", label).set("dir", true).set("path", i18n::toUtf8(canonical));
        };
        add("下载", downloads);
        add("桌面", desktop);
        add("文档", documents);
        if (fixtureDirectory_.empty()) {
            const DWORD mask = GetLogicalDrives();
            for (int i = 0; i < 26; ++i) {
                if (!(mask & (1u << i))) continue;
                std::wstring drive = L"A:\\";
                drive[0] += static_cast<wchar_t>(i);
                add(i18n::toUtf8(drive), drive);
            }
        }
        return reply(response, doc);
    }
    std::wstring base;
    if (!selectedDirectory(path, base)) return replyError(response, "无权访问该目录或路径不存在", 403);
    if (listing) {
        auto items = root.addArr("entries");
        WIN32_FIND_DATAW entry{};
        HANDLE search = FindFirstFileExW(fs::join(base, L"*").c_str(), FindExInfoBasic, &entry,
                                         FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (search == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_NOT_FOUND) return reply(response, doc);
            return replyError(response, "无法读取文件夹", 403);
        }
        size_t count = 0;
        do {
            if (entry.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_DEVICE)) continue;
            auto leaf = i18n::toUtf8(entry.cFileName);
            if (!transfer_path::isValidWindowsSegment(leaf)) continue;
            if (++count > 50000) break;
            const uint64_t size = (uint64_t(entry.nFileSizeHigh) << 32) | entry.nFileSizeLow;
            const auto& ft = entry.ftLastWriteTime;
            const uint64_t ticks = (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
            items.pushObj().set("name", leaf).set("dir", bool(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                .set("size", size).set("modified", int64_t(ticks / 10000) - int64_t(11644473600000LL));
        } while (FindNextFileW(search, &entry));
        const DWORD result = GetLastError();
        FindClose(search);
        if (count > 50000) return replyError(response, "单个文件夹超过 50000 项", 413);
        if (result != ERROR_NO_MORE_FILES) return replyError(response, "文件夹读取中断", 500);
        return reply(response, doc);
    }
    if (!transfer_path::isValidWindowsSegment(name) || i18n::toUtf8(i18n::toWide(name)) != name)
        return replyError(response, "名称无效", 400);
    const auto target = fs::join(base, i18n::toWide(name));
    if (request.path == "/api/files/mkdir") {
        if (!CreateDirectoryW(target.c_str(), nullptr)) {
            if (GetLastError() == ERROR_ALREADY_EXISTS) return replyError(response, "同名项目已存在", 409);
            return replyError(response, "无法创建文件夹", 403);
        }
        return reply(response, doc);
    }
    if (isReparsePoint(target) || !fs::isRegularFile(target) ||
        !response.file(target, "application/octet-stream", &request))
        return replyError(response, "文件不可读取", 403);
    std::string encoded;
    for (unsigned char ch : name) {
        constexpr char hex[] = "0123456789ABCDEF";
        encoded += '%';
        encoded += hex[ch >> 4];
        encoded += hex[ch & 15];
    }
    response.set_header("Content-Disposition", "attachment; filename*=UTF-8''" + encoded);
}

bool openClipboardRetry(HWND owner = nullptr) {
    for (int i = 0; i < 6; ++i) {
        if (OpenClipboard(owner)) return true;
        Sleep(10);
    }
    return false;
}
// 在用户权限下验证文件。先取出路径再释放剪贴板，避免目录检查阻塞其他应用。
void Transfer::prepareCopy(FileCopyIntent& intent) const {
    const auto now=GetTickCount64();
    if (!intent.pending(now)) return;
    const auto seq=GetClipboardSequenceNumber();
    const auto ticket=intent.eligible(seq,now);
    if (!ticket) return;
    auto data=copiedFiles(seq);
    if (data) intent.finish(ticket,false,GetTickCount64(),std::move(*data));
    else intent.finish(ticket,true,GetTickCount64());
}

namespace {
// 只向本次子进程传递一个匿名映射句柄。路径不进入命令行、日志或临时文件。
constexpr DWORD copyBytes=32*1024*1024;
constexpr DWORD copyMagic=0x54524339;
struct CopyHeader { DWORD magic,sequence,used; };
struct CopyHandle {
    HANDLE value=nullptr;
    ~CopyHandle() { if(value) CloseHandle(value); }
};
struct CopyView {
    void* address;
    ~CopyView() { if(address) UnmapViewOfFile(address); }
};
enum CopyResult : DWORD { copyOk, invalidCopy, busyCopy, staleCopy, emptyCopy, dropUnavailable,
                          badDrop, largeDrop, longPath, noUser, launchFailed, timedOut, badReply };
DWORD readPaths(DWORD sequence,std::vector<std::wstring>& paths) {
    if (!openClipboardRetry()) return busyCopy;
    struct Close { ~Close() { CloseClipboard(); } } guard;
    if (GetClipboardSequenceNumber()!=sequence) return staleCopy;
    if (!CountClipboardFormats()) return emptyCopy;
    if (!IsClipboardFormatAvailable(CF_HDROP)) return copyOk;
    auto drop=static_cast<HDROP>(GetClipboardData(CF_HDROP));
    if (!drop) return dropUnavailable;
    const UINT count=DragQueryFileW(drop,0xFFFFFFFF,nullptr,0);
    if (!count) return badDrop;
    if (count>50000) return largeDrop;
    size_t total=sizeof(CopyHeader);
    for (UINT i=0;i<count;++i) {
        UINT len=DragQueryFileW(drop,i,nullptr,0);
        if (!len || len>1024) return longPath;
        total+=(len+1)*sizeof(wchar_t);
        if (total>copyBytes) return largeDrop;
        std::wstring path(len+1,L'\0');
        if (DragQueryFileW(drop,i,path.data(),len+1)!=len) return badDrop;
        path.resize(len);
        paths.push_back(std::move(path));
    }
    return copyOk;
}

DWORD readInUserProcess(DWORD seq,HANDLE token,std::vector<std::wstring>& paths,DWORD& error) {
    SECURITY_ATTRIBUTES security{sizeof(security),nullptr,TRUE};
    CopyHandle mapping{CreateFileMappingW(INVALID_HANDLE_VALUE,&security,PAGE_READWRITE,0,copyBytes,nullptr)};
    if (!mapping.value) {error=GetLastError();return launchFailed;}
    CopyView view{MapViewOfFile(mapping.value,FILE_MAP_WRITE,0,0,copyBytes)};
    if (!view.address) {error=GetLastError();return launchFailed;}
    auto header=static_cast<CopyHeader*>(view.address);
    *header={copyMagic,seq,0};
    SIZE_T bytes=0;
    InitializeProcThreadAttributeList(nullptr,1,0,&bytes);
    std::vector<BYTE> memory(bytes);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb=sizeof(si);
    wchar_t desktop[]=L"winsta0\\default";
    si.StartupInfo.lpDesktop=desktop;
    si.lpAttributeList=reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList,1,0,&bytes)) {error=GetLastError();return launchFailed;}
    struct Attributes { LPPROC_THREAD_ATTRIBUTE_LIST p; ~Attributes(){DeleteProcThreadAttributeList(p);} } attrs{si.lpAttributeList};
    if (!UpdateProcThreadAttribute(si.lpAttributeList,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            &mapping.value,sizeof(HANDLE),nullptr,nullptr)) {error=GetLastError();return launchFailed;}
    wchar_t self[32768]{};
    DWORD n=GetModuleFileNameW(nullptr,self,32768);
    if (!n || n>=32768) return launchFailed;
    auto dir=fs::parentPath(self);
    auto exe=fs::join(dir,L"TailRemote.exe");
    auto cmd=L"\""+exe+L"\" --read-copy "+std::to_wstring(reinterpret_cast<uintptr_t>(mapping.value));
    PROCESS_INFORMATION pi{};
    const DWORD flags=CREATE_UNICODE_ENVIRONMENT|EXTENDED_STARTUPINFO_PRESENT|CREATE_NO_WINDOW;
    void* env=nullptr;
    if (!CreateEnvironmentBlock(&env,token,FALSE)) {error=GetLastError();return launchFailed;}
    BOOL ok=CreateProcessAsUserW(token,exe.c_str(),cmd.data(),nullptr,nullptr,TRUE,flags,env,dir.c_str(),&si.StartupInfo,&pi);
    if (!ok) error=GetLastError();
    if (env) DestroyEnvironmentBlock(env);
    if (!ok) return launchFailed;
    CopyHandle process{pi.hProcess},thread{pi.hThread};
    if (WaitForSingleObject(pi.hProcess,3000)!=WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess,timedOut);
        return timedOut;
    }
    DWORD code=0;
    if (!GetExitCodeProcess(pi.hProcess,&code)) return badReply;
    if (code) return code;
    const DWORD used=header->used;
    if (header->magic!=copyMagic || header->sequence!=seq || used>(copyBytes-sizeof(CopyHeader))/sizeof(wchar_t))
        return badReply;
    // 低权限进程返回的数据先复制，再做有界解析及常规文件访问检查。
    std::wstring list(reinterpret_cast<wchar_t*>(header+1),used);
    for (size_t start=0;start<list.size();) {
        auto end=list.find(L'\0',start);
        if (end==list.npos || end==start || end-start>1024 || paths.size()>=50000) return badReply;
        paths.push_back(list.substr(start,end-start));
        start=end+1;
    }
    return copyOk;
}
}

int Transfer::readUserClipboard(const wchar_t* argument) {
    if (!argument || !*argument || queryLocalSystemProcess()!=0) return invalidCopy;
    wchar_t* end=nullptr;
    const auto value=wcstoull(argument,&end,10);
    if (!value || *end) return invalidCopy;
    CopyView view{MapViewOfFile(reinterpret_cast<HANDLE>(value),FILE_MAP_WRITE,0,0,copyBytes)};
    if (!view.address) return invalidCopy;
    auto header=static_cast<CopyHeader*>(view.address);
    if (header->magic!=copyMagic || header->used) return invalidCopy;
    std::vector<std::wstring> paths;
    auto result=readPaths(header->sequence,paths);
    if (result) return result;
    auto out=reinterpret_cast<wchar_t*>(header+1);
    DWORD used=0;
    for (const auto& path:paths) {
        memcpy(out+used,path.c_str(),(path.size()+1)*sizeof(wchar_t));
        used+=static_cast<DWORD>(path.size()+1);
    }
    header->used=used;
    return copyOk;
}

std::optional<std::string> Transfer::copiedFiles(DWORD sequence) const {
    std::vector<std::wstring> paths;
    DWORD result=0,error=0;
    const int system=queryLocalSystemProcess();
    if (system<0) return R"({"error":"无法确认被控端用户身份"})";
    if (system || !fixtureDirectory_.empty()) {
        // 已确认的文字和图片无需启动文件读取程序。
        if (!IsClipboardFormatAvailable(CF_HDROP) &&
            (IsClipboardFormatAvailable(CF_UNICODETEXT) || IsClipboardFormatAvailable(CF_DIB)))
            return R"({"entries":[]})";
        CopyHandle token{system ? querySessionUserToken() : nullptr};
        // 手动测试使用自身的用户令牌，走同一条环境创建与进程启动路径。
        if (!system && !OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY|TOKEN_DUPLICATE|TOKEN_ASSIGN_PRIMARY,&token.value))
            return R"({"error":"测试用户令牌不可用"})";
        if (system && !token.value) return R"({"error":"无法获取被控机登录用户"})";
        result=readInUserProcess(sequence,token.value,paths,error);
    } else {
        std::lock_guard lock(mutex_);
        result=readPaths(sequence,paths);
    }
    if (result==staleCopy && GetClipboardSequenceNumber()==sequence)
        return R"({"error":"登录用户与被控服务的剪贴板序号不一致"})";
    if (result==staleCopy || result==busyCopy || result==emptyCopy) return std::nullopt;
    if (result==largeDrop) return R"({"error":"所选项目过多，请分批复制"})";
    if (result==longPath) return R"({"error":"文件路径过长"})";
    if (result==timedOut) return R"({"error":"被控机文件列表读取超时"})";
    if (result==dropUnavailable || result==badDrop) return R"({"error":"被控机未能提供有效的文件拖放列表"})";
    if (result!=copyOk) {
        auto failure=MutJsonDoc::object();
        failure.root().set("error",std::string("被控机读取程序失败，代码 ")+std::to_string(result)+"/"+std::to_string(error));
        return failure.dump();
    }
    if (paths.empty()) return R"({"entries":[]})";
    SessionUserImpersonation user;
    if (!user.ok) return R"({"error":"无法读取当前用户文件"})";
    auto doc=MutJsonDoc::object();
    auto entries=doc.root().addArr("entries");
    for (const auto& path:paths) {
        std::wstring folder;
        const auto name=i18n::toUtf8(fs::filename(path));
        if (!transfer_path::isValidWindowsSegment(name) ||
            !selectedDirectory(i18n::toUtf8(fs::parentPath(path)),folder) || isReparsePoint(path))
            return R"({"error":"仅支持可访问的本地文件和普通目录"})";
        const bool dir=fs::isDirectory(path);
        uint64_t size=0;
        if (!dir && (!fs::isRegularFile(path) || !fs::fileSize(path,size)))
            return R"({"error":"复制的文件无法读取"})";
        entries.pushObj().set("name",name).set("path",i18n::toUtf8(folder)).set("dir",dir).set("size",size);
    }
    return doc.dump();
}

bool Transfer::registerProbedFolder(const std::string& utf8Path) const {
    if (utf8Path.empty() || utf8Path.size() > 2048) return false;
    std::wstring canonical;
    {
        SessionUserImpersonation impersonate(/*requireInService=*/false);
        if (!impersonate.ok) return false;
        if (!canonicalizeRealDirectory(i18n::toWide(utf8Path), canonical)) return false;
    }
    const std::wstring key = lowercasePath(canonical);
    const uint64_t nowMs = GetTickCount64();
    constexpr uint64_t kTtlMs = 15ULL * 60ULL * 1000ULL;
    std::lock_guard lock(probedFoldersMutex_);
    probedFolders_.erase(
        std::remove_if(probedFolders_.begin(), probedFolders_.end(),
                       [&](const ProbedFolderEntry& item) {
                           return item.activeCount <= 0 && item.expiresAtMs <= nowMs;
                       }),
        probedFolders_.end());
    for (auto& item : probedFolders_) {
        if (item.key == key) {
            item.expiresAtMs = nowMs + kTtlMs;
            return true;
        }
    }
    if (probedFolders_.size() >= 64) {
        auto it = std::find_if(probedFolders_.begin(), probedFolders_.end(),
                               [](const ProbedFolderEntry& item) { return item.activeCount <= 0; });
        if (it != probedFolders_.end()) probedFolders_.erase(it);
    }
    probedFolders_.push_back(ProbedFolderEntry{key, nowMs + kTtlMs, 0});
    return true;
}

void Transfer::releaseProbedFolderLease(const std::wstring& leaseKey) const {
    if (leaseKey.empty()) return;
    const uint64_t nowMs = GetTickCount64();
    constexpr uint64_t kTtlMs = 15ULL * 60ULL * 1000ULL;
    std::lock_guard lock(probedFoldersMutex_);
    for (auto& entry : probedFolders_) {
        if (entry.key == leaseKey) {
            entry.activeCount = std::max(0, entry.activeCount - 1);
            entry.expiresAtMs = nowMs + kTtlMs;
            break;
        }
    }
}

bool Transfer::validateFolderDestination(const std::string& rawDestinationPath, std::wstring& outCanonical,
                                         std::string* err, int* httpStatus,
                                         bool acquireLease, std::wstring* outLeaseKey) const {
    auto fail = [&](int status, const char* msg) {
        if (httpStatus) *httpStatus = status;
        if (err) *err = msg;
        return false;
    };
    if (rawDestinationPath.empty() || rawDestinationPath.size() > 2048) {
        return fail(400, "Invalid destination folder.");
    }
    const std::string decoded = transfer_path::percentDecodeLenient(rawDestinationPath);
    if (decoded.empty() || decoded.size() > 2048) {
        return fail(400, "Invalid destination folder.");
    }
    for (unsigned char c : decoded) {
        if (c < 0x20 || c == 0x7F) return fail(400, "Invalid destination folder.");
    }
    const std::wstring wide = i18n::toWide(decoded);
    if (!canonicalizeRealDirectory(wide, outCanonical)) {
        return fail(400, "Invalid destination folder.");
    }

    const std::wstring key = lowercasePath(outCanonical);
    const uint64_t nowMs = GetTickCount64();
    constexpr uint64_t kTtlMs = 15ULL * 60ULL * 1000ULL;
    bool isProbed = false;
    {
        std::lock_guard lock(probedFoldersMutex_);
        for (auto& entry : probedFolders_) {
            if (entry.key == key && (entry.activeCount > 0 || entry.expiresAtMs > nowMs)) {
                entry.expiresAtMs = nowMs + kTtlMs;
                if (acquireLease) {
                    ++entry.activeCount;
                    if (outLeaseKey) *outLeaseKey = key;
                }
                isProbed = true;
                break;
            }
        }
    }
    if (!isProbed) {
        return fail(403, "Destination folder is not permitted.");
    }
    return true;
}

bool Transfer::createUploadFile(const std::string& rawFilename, const std::string& destination,
                                UploadFile& out, std::string* err,
                                const std::string& rawRelativePath,
                                const std::string& transferId,
                                int* httpStatus,
                                const std::string& rawDestinationPath) const {
    return createUploadEntry(/*isDirectory=*/false, rawFilename, destination, out, err, rawRelativePath, transferId, httpStatus, rawDestinationPath);
}

bool Transfer::createUploadDirectory(const std::string& rawFilename, const std::string& destination,
                                     UploadFile& out, std::string* err,
                                     const std::string& rawRelativePath,
                                     const std::string& transferId,
                                     int* httpStatus,
                                     const std::string& rawDestinationPath) const {
    return createUploadEntry(/*isDirectory=*/true, rawFilename, destination, out, err, rawRelativePath, transferId, httpStatus, rawDestinationPath);
}

bool Transfer::createUploadEntry(bool isDirectory, const std::string& rawFilename, const std::string& destination,
                                 UploadFile& out, std::string* err,
                                 const std::string& rawRelativePath,
                                 const std::string& transferId,
                                 int* httpStatus,
                                 const std::string& rawDestinationPath) const {
    auto fail = [&](int status, const char* msg) {
        if (httpStatus) *httpStatus = status;
        if (err) *err = msg;
        return false;
    };
    if (!transferId.empty() && !transfer_path::isValidTransferId(transferId)) {
        return fail(400, "Invalid transfer ID.");
    }

    std::vector<std::string> dirSegments;
    std::wstring leafWide;
    if (!rawRelativePath.empty()) {
        auto parsed = transfer_path::parseSafeRelativePath(rawRelativePath, /*percentDecode=*/true);
        if (!parsed) return fail(400, "Invalid relative path.");
        if (isDirectory) {
            dirSegments = std::move(*parsed);
        } else {
            leafWide = i18n::toWide(parsed->back());
            parsed->pop_back();
            dirSegments = std::move(*parsed);
        }
    } else {
        leafWide = sanitizeFilename(rawFilename);
        if (isDirectory) {
            dirSegments.push_back(i18n::toUtf8(leafWide));
        }
    }

    const bool reserveTopDir =
        destination != "clipboard" &&
        !transferId.empty() &&
        !dirSegments.empty();

    if (destination == "clipboard" && !transferId.empty()) {
        dirSegments.insert(dirSegments.begin(), transferId);
    }

    auto resolveBaseAndCreate = [&](const std::wstring& baseDir) -> bool {
        if (reserveTopDir) {
            std::lock_guard lock(dirReservationMutex_);
            auto resolved = dirReservations_.resolveOrReserve(
                destination,
                transferId,
                dirSegments[0],
                [&](const std::string& candidate) -> transfer_path::DirReserveResult {
                    std::wstring full = fs::join(baseDir, i18n::toWide(candidate));
                    if (CreateDirectoryW(full.c_str(), nullptr)) {
                        return transfer_path::DirReserveResult::Created;
                    }
                    const DWORD createErr = GetLastError();
                    if (createErr == ERROR_ALREADY_EXISTS) {
                        return transfer_path::DirReserveResult::Exists;
                    }
                    return transfer_path::DirReserveResult::Error;
                });
            if (!resolved) {
                return fail(500, "Could not reserve destination directory");
            }
            dirSegments[0] = std::move(*resolved);
        }

        std::wstring targetDir;
        if (!ensureSafeSubdirectories(baseDir, dirSegments, targetDir, err)) {
            if (httpStatus) *httpStatus = 400;
            return false;
        }
        if (isDirectory) {
            out.handle = INVALID_HANDLE_VALUE;
            out.path = std::move(targetDir);
            out.relativePath = transfer_path::joinPosixRelativePath(dirSegments);
            return true;
        }
        if (!createExclusiveFile(targetDir, leafWide, out, err)) {
            if (httpStatus) *httpStatus = 500;
            return false;
        }
        dirSegments.push_back(i18n::toUtf8(fs::filename(out.path)));
        out.relativePath = transfer_path::joinPosixRelativePath(dirSegments);
        return true;
    };

    if (!fixtureDirectory_.empty()) {
        return resolveBaseAndCreate(fixtureDirectory_);
    }

    std::wstring baseDir;
    if (destination == "folder") {
        // Validation runs after SessionUserImpersonation below.
    } else if (destination == "desktop") {
        if (!knownFolder(FOLDERID_Desktop, baseDir, err)) {
            if (httpStatus) *httpStatus = 500;
            return false;
        }
    } else if (destination == "clipboard") {
        if (!clipboardTempDir(baseDir, err)) {
            if (httpStatus) *httpStatus = 500;
            return false;
        }
    } else {
        if (!knownFolder(FOLDERID_Downloads, baseDir, err)) {
            if (httpStatus) *httpStatus = 500;
            return false;
        }
    }

    SessionUserImpersonation impersonate(/*requireInService=*/true);
    if (!impersonate.ok) {
        if (httpStatus) *httpStatus = 500;
        if (err) *err = impersonate.error.empty() ? "Active user session unavailable for clipboard file access." : impersonate.error;
        return false;
    }
    std::wstring acquiredLeaseKey;
    if (destination == "folder") {
        if (!validateFolderDestination(rawDestinationPath, baseDir, err, httpStatus,
                                       /*acquireLease=*/!isDirectory, &acquiredLeaseKey)) {
            return false;
        }
    }
    if (destination == "clipboard") {
        if (!fs::createDirectories(baseDir) || isReparsePoint(baseDir)) {
            return fail(500, "Could not create clipboard directory");
        }
    }

    if (!resolveBaseAndCreate(baseDir)) {
        if (!acquiredLeaseKey.empty()) releaseProbedFolderLease(acquiredLeaseKey);
        return false;
    }
    out.folderLeaseKey = std::move(acquiredLeaseKey);
    if (destination == "clipboard") {
        cleanupStaleClipboardTempFilesInDir(baseDir);
    }
    return true;
}

std::optional<Transfer::DownloadEntry> Transfer::lookupDownload(const std::string& token) const {
    std::lock_guard lock(mutex_);
    for (const auto& [key, entry] : downloads_) {
        if (key == token) {
            if (fs::isRegularFile(entry.path)) return entry;
            return std::nullopt;
        }
    }
    return std::nullopt;
}

} // namespace tv
