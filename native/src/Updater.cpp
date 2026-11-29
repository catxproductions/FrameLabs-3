#include "framelabs/Updater.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <thread>
#include <mutex>
#include <vector>
#include <algorithm>
#include <stdexcept>
#include <iterator>
#include <cctype>

#ifndef FL3_VERSION
#define FL3_VERSION "0.4.0"
#endif

namespace framelabs::updater {
namespace {
constexpr wchar_t kReleaseApi[] = L"/repos/catxproductions/FrameLabs-3/releases/latest";

std::mutex g_mutex;
Status g_status;
std::thread g_worker;
bool g_running = false;
std::wstring g_exeUrl, g_hashUrl;
std::filesystem::path g_stagedFile;

struct UrlParts { std::wstring host, path; INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT; bool secure = true; };

bool crackUrl(const std::wstring& url, UrlParts& parts) {
    URL_COMPONENTS c{}; c.dwStructSize = sizeof(c);
    c.dwSchemeLength = c.dwHostNameLength = c.dwUrlPathLength = c.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &c)) return false;
    parts.host.assign(c.lpszHostName, c.dwHostNameLength);
    parts.path.assign(c.lpszUrlPath, c.dwUrlPathLength);
    if (c.dwExtraInfoLength) parts.path.append(c.lpszExtraInfo, c.dwExtraInfoLength);
    parts.port = c.nPort; parts.secure = c.nScheme == INTERNET_SCHEME_HTTPS;
    return true;
}

bool requestBytes(const std::wstring& url, std::vector<unsigned char>& out) {
    UrlParts parts; if (!crackUrl(url, parts)) return false;
    HINTERNET session = WinHttpOpen(L"FrameLabs-Update-Service/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return false;
    WinHttpSetTimeouts(session, 7000, 7000, 12000, 20000);
    HINTERNET connection = WinHttpConnect(session, parts.host.c_str(), parts.port, 0);
    HINTERNET request = connection ? WinHttpOpenRequest(connection, L"GET", parts.path.c_str(),
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        parts.secure ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    bool ok = request && WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(request, nullptr);
    DWORD statusCode = 0, size = sizeof(statusCode);
    if (ok) ok = WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &size, WINHTTP_NO_HEADER_INDEX) && statusCode >= 200 && statusCode < 300;
    while (ok) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request, &available)) { ok = false; break; }
        if (!available) break;
        const size_t old = out.size(); out.resize(old + available);
        DWORD read = 0;
        if (!WinHttpReadData(request, out.data() + old, available, &read)) { ok = false; break; }
        out.resize(old + read);
        if (!read) break;
        if (out.size() > 250u * 1024u * 1024u) { ok = false; break; }
    }
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    return ok;
}

std::string asString(const std::vector<unsigned char>& bytes) {
    return std::string(bytes.begin(), bytes.end());
}
std::wstring widen(const std::string& value) {
    if (value.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0);
    std::wstring out(n, L'\0'); MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), out.data(), n);
    return out;
}
std::string jsonStringField(const std::string& json, const std::string& key) {
    const std::regex re("\"" + key + "\"\\s*:\\s*\"([^\"]*)\"");
    std::smatch m; return std::regex_search(json, m, re) ? m[1].str() : std::string{};
}
std::string assetUrl(const std::string& json, const std::string& name) {
    const std::regex re("\\\"name\\\"\\s*:\\s*\\\"" + name +
        "\\\"[\\s\\S]{0,5000}?\\\"browser_download_url\\\"\\s*:\\s*\\\"([^\\\"]+)\\\"");
    std::smatch m; return std::regex_search(json, m, re) ? m[1].str() : std::string{};
}
std::string normalizeVersion(std::string v) {
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v.erase(v.begin());
    return v;
}
std::vector<unsigned long long> versionParts(std::string v) {
    v = normalizeVersion(v); std::vector<unsigned long long> out; std::stringstream ss(v); std::string part;
    while (std::getline(ss, part, '.')) {
        unsigned long long n = 0;
        try { n = std::stoull(part); } catch (...) { n = 0; }
        out.push_back(n);
    }
    return out;
}
bool newer(const std::string& latest, const std::string& current) {
    auto a = versionParts(latest), b = versionParts(current);
    const size_t n = std::max(a.size(), b.size());
    a.resize(n); b.resize(n);
    return std::lexicographical_compare(b.begin(), b.end(), a.begin(), a.end());
}
bool sha256File(const std::filesystem::path& path, std::string& hex) {
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
    DWORD objectSize = 0, got = 0, hashSize = 0;
    bool ok = BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objectSize), sizeof(objectSize), &got, 0) >= 0 &&
        BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashSize), sizeof(hashSize), &got, 0) >= 0;
    std::vector<unsigned char> object(objectSize), digest(hashSize);
    if (ok) ok = BCryptCreateHash(alg, &hash, object.data(), objectSize, nullptr, 0, 0) >= 0;
    std::ifstream in(path, std::ios::binary); std::vector<unsigned char> buffer(1024 * 1024);
    while (ok && in) {
        in.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto count = in.gcount();
        if (count > 0) ok = BCryptHashData(hash, buffer.data(), static_cast<ULONG>(count), 0) >= 0;
    }
    if (ok) ok = BCryptFinishHash(hash, digest.data(), hashSize, 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return false;
    static constexpr char digits[] = "0123456789abcdef";
    hex.clear(); hex.reserve(digest.size() * 2);
    for (unsigned char b : digest) { hex.push_back(digits[b >> 4]); hex.push_back(digits[b & 15]); }
    return true;
}
void setStatus(State state, const std::string& message) {
    std::lock_guard<std::mutex> lock(g_mutex); g_status.state = state; g_status.message = message;
}
void finishWorker() { std::lock_guard<std::mutex> lock(g_mutex); g_running = false; }
bool beginWorker() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_running) return false;
    if (g_worker.joinable()) g_worker.join();
    g_running = true; return true;
}
void checkWorker() {
    try {
        std::vector<unsigned char> bytes;
        if (!requestBytes(L"https://api.github.com" + std::wstring(kReleaseApi), bytes))
            throw std::runtime_error("Could not contact GitHub Releases. Check your internet connection.");
        const std::string json = asString(bytes);
        const std::string tag = jsonStringField(json, "tag_name");
        const std::string exe = assetUrl(json, "FrameLabs3.exe");
        const std::string hash = assetUrl(json, "FrameLabs3.exe.sha256");
        if (tag.empty() || exe.empty() || hash.empty())
            throw std::runtime_error("The latest release is missing updater assets. Try again after the release finishes publishing.");
        const std::string current = FL3_VERSION;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_status.currentVersion = current; g_status.latestVersion = normalizeVersion(tag);
            g_exeUrl = widen(exe); g_hashUrl = widen(hash);
            if (newer(tag, current)) { g_status.state = State::Available; g_status.message = "Update " + normalizeVersion(tag) + " is available."; }
            else { g_status.state = State::UpToDate; g_status.message = "You're running the latest version."; }
        }
    } catch (const std::exception& e) { setStatus(State::Failed, e.what()); }
    finishWorker();
}
void downloadWorker() {
    try {
        std::wstring exeUrl, hashUrl;
        { std::lock_guard<std::mutex> lock(g_mutex); exeUrl = g_exeUrl; hashUrl = g_hashUrl; }
        setStatus(State::Downloading, "Downloading FrameLabs 3 update...");
        std::vector<unsigned char> exeBytes, hashBytes;
        if (!requestBytes(exeUrl, exeBytes) || exeBytes.empty()) throw std::runtime_error("The update download failed.");
        if (!requestBytes(hashUrl, hashBytes) || hashBytes.empty()) throw std::runtime_error("Could not download the update checksum.");
        wchar_t temp[MAX_PATH]{}; if (!GetTempPathW(MAX_PATH, temp)) throw std::runtime_error("Could not locate the Windows temporary folder.");
        g_stagedFile = std::filesystem::path(temp) / (L"FrameLabs3-update-" + std::to_wstring(GetCurrentProcessId()) + L".exe");
        { std::ofstream out(g_stagedFile, std::ios::binary | std::ios::trunc); if (!out) throw std::runtime_error("Could not create the temporary update file."); out.write(reinterpret_cast<const char*>(exeBytes.data()), static_cast<std::streamsize>(exeBytes.size())); if (!out) throw std::runtime_error("Could not save the downloaded update."); }
        std::string actual;
        if (!sha256File(g_stagedFile, actual)) throw std::runtime_error("Windows could not verify the downloaded update.");
        std::string expected = asString(hashBytes);
        std::smatch m;
        if (!std::regex_search(expected, m, std::regex("([a-fA-F0-9]{64})")))
            throw std::runtime_error("The release checksum is malformed. The file was not installed.");
        std::string expectedHash = m[1].str();
        std::transform(expectedHash.begin(), expectedHash.end(), expectedHash.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (actual != expectedHash) throw std::runtime_error("The update checksum did not match. The file was not installed.");
        setStatus(State::ReadyToInstall, "Update downloaded and verified. Ready to restart.");
    } catch (const std::exception& e) { setStatus(State::Failed, e.what()); }
    finishWorker();
}
std::filesystem::path executablePath() {
    wchar_t path[32768]{}; const DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    return n ? std::filesystem::path(path) : std::filesystem::path{};
}
}

const char* currentVersion() { return FL3_VERSION; }
void startCheck() {
    if (!beginWorker()) return;
    setStatus(State::Checking, "Checking GitHub for updates...");
    g_worker = std::thread(checkWorker);
}
void startDownload() {
    if (!beginWorker()) return;
    { std::lock_guard<std::mutex> lock(g_mutex); if (g_status.state != State::Available) { g_running = false; return; } }
    g_worker = std::thread(downloadWorker);
}
Status getStatus() { std::lock_guard<std::mutex> lock(g_mutex); return g_status; }
bool installAndRestart() {
    Status s = getStatus();
    if (s.state != State::ReadyToInstall || g_stagedFile.empty()) return false;

    const auto exe = executablePath();
    wchar_t temp[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, temp)) {
        setStatus(State::Failed, "Could not locate the Windows temporary folder.");
        return false;
    }

    // Run a temporary copy of this same executable. That copy contains FLUS
    // mode, but is not the installed image that must be replaced.
    const auto helper = std::filesystem::path(temp) /
        (L"FrameLabs3-FLUS-" + std::to_wstring(GetCurrentProcessId()) + L".exe");
    std::error_code ec;
    std::filesystem::copy_file(exe, helper, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        setStatus(State::Failed, "Could not prepare the built-in updater in the temporary folder.");
        return false;
    }

    const auto backup = exe.wstring() + L".flus-backup";
    std::wstring command = L"\"" + helper.wstring() + L"\" --flus-update --pid " +
        std::to_wstring(GetCurrentProcessId()) + L" --target \"" + exe.wstring() +
        L"\" --staged \"" + g_stagedFile.wstring() + L"\" --backup \"" +
        backup + L"\"";

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const BOOL started = CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr,
        FALSE, CREATE_NO_WINDOW, nullptr, exe.parent_path().c_str(), &startup, &process);
    if (!started) {
        DeleteFileW(helper.c_str());
        setStatus(State::Failed, "Could not start the built-in FLUS updater.");
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);

    // The helper is waiting for this process to exit before replacing the EXE.
    ExitProcess(0);
    return true;
}

int runUpdateHelperMode() {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 2;

    auto value = [&](const wchar_t* key) -> std::wstring {
        for (int i = 1; i + 1 < argc; ++i)
            if (_wcsicmp(argv[i], key) == 0) return argv[i + 1];
        return {};
    };
    const auto pidText = value(L"--pid");
    const std::filesystem::path target(value(L"--target"));
    const std::filesystem::path staged(value(L"--staged"));
    const std::filesystem::path backup(value(L"--backup"));
    LocalFree(argv);

    if (pidText.empty() || target.empty() || staged.empty() || backup.empty()) return 2;
    DWORD pid = 0;
    try { pid = static_cast<DWORD>(std::stoul(pidText)); }
    catch (...) { return 2; }

    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (parent) {
        const DWORD waited = WaitForSingleObject(parent, 60000);
        CloseHandle(parent);
        if (waited != WAIT_OBJECT_0) return 7;
    }

    if (!std::filesystem::exists(staged) || !std::filesystem::exists(target)) return 3;
    DeleteFileW(backup.c_str());
    if (!MoveFileExW(target.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return 4;
    if (!MoveFileExW(staged.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        MoveFileExW(backup.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        return 5;
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    std::wstring command = L"\"" + target.wstring() + L"\"";
    const BOOL launched = CreateProcessW(target.c_str(), command.data(), nullptr, nullptr,
        FALSE, 0, nullptr, target.parent_path().c_str(), &startup, &process);
    if (!launched) {
        DeleteFileW(target.c_str());
        MoveFileExW(backup.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        return 6;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);

    // The helper is a temporary copy of the old executable; remove it after exit.
    wchar_t self[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (length && length < MAX_PATH)
        MoveFileExW(self, nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    return 0;
}
}
#else
namespace framelabs::updater {
void startCheck() {} void startDownload() {} Status getStatus() { return {}; } bool installAndRestart() { return false; } int runUpdateHelperMode() { return 2; } const char* currentVersion() { return "0.0.0"; }
}
#endif
