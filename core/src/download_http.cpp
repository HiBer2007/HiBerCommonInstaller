#include <filesystem>
// hci::download - HTTP transport helpers (segmented multi-thread downloads).

#include "hci/download_http.h"

#include "hci/exec.h"
#include "hci/log.h"

#include <cpr/cpr.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace hci {
namespace download {

namespace fs = std::filesystem;

namespace {

constexpr long long kMinSegmentBytes = 1024 * 1024; // 1 MiB
constexpr int kMaxThreads = 16;
constexpr int kStallBytesPerSec = 1024;
constexpr int kStallSeconds = 120;

long long parseHeaderSize(const std::string& value)
{
    if (value.empty()) return -1;
    try {
        return std::stoll(value);
    } catch (...) {
        return -1;
    }
}

bool transferToFile(const std::string& url, const fs::path& path,
                    bool ranged, long long start, long long end,
                    long long maxSeconds,
                    const std::function<void(long long)>& onBytes,
                    std::string& error)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "cannot open output file: " + path.u8string();
        return false;
    }

    std::function<bool(std::string_view, intptr_t)> onWrite =
        [&out, &onBytes](std::string_view data, intptr_t) {
            out.write(data.data(), static_cast<std::streamsize>(data.size()));
            if (!out.good()) return false;
            if (onBytes) onBytes(static_cast<long long>(data.size()));
            return true;
        };

    cpr::Session session;
    session.SetUrl(cpr::Url{url});
    session.SetRedirect(cpr::Redirect{true});
    session.SetConnectTimeout(cpr::ConnectTimeout{30000});
    session.SetLowSpeed(cpr::LowSpeed{kStallBytesPerSec, kStallSeconds});
    if (maxSeconds > 0)
        session.SetTimeout(cpr::Timeout{
            static_cast<std::int32_t>((std::min)(maxSeconds, 86400LL) * 1000)});
    session.SetWriteCallback(cpr::WriteCallback{onWrite});
    if (ranged) {
        session.SetHeader(cpr::Header{{"Range",
            "bytes=" + std::to_string(start) + "-" + std::to_string(end)}});
    }

    cpr::Response r = session.Get();
    out.close();

    if (!r.error.message.empty()) {
        error = r.error.message;
        return false;
    }
    if (ranged && r.status_code != 206) {
        error = r.status_code == 200
            ? "server ignored the Range request"
            : "HTTP " + std::to_string(r.status_code);
        return false;
    }
    if (!ranged && (r.status_code < 200 || r.status_code >= 300)) {
        error = "HTTP " + std::to_string(r.status_code);
        return false;
    }
    return true;
}

bool concatParts(const fs::path& dest, const std::vector<fs::path>& parts,
                 long long expectedSize, std::string& error)
{
    std::ofstream out(dest, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "cannot open output file: " + dest.u8string();
        return false;
    }
    std::vector<char> buffer(1024 * 1024);
    for (const auto& part : parts) {
        std::ifstream in(part, std::ios::binary);
        if (!in) {
            error = "cannot open segment: " + part.u8string();
            return false;
        }
        while (in) {
            in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize got = in.gcount();
            if (got > 0) out.write(buffer.data(), got);
        }
    }
    out.close();
    std::error_code ec;
    const auto size = fs::file_size(dest, ec);
    if (ec || (expectedSize > 0 && static_cast<long long>(size) != expectedSize)) {
        error = "size mismatch after merge: expected " + std::to_string(expectedSize)
            + ", got " + std::to_string(static_cast<long long>(size));
        return false;
    }
    return true;
}

void removeQuiet(const fs::path& path)
{
    std::error_code ec;
    fs::remove(path, ec);
}

bool resolveGitHubAssetViaPowerShell(const std::string& repo,
                                     const std::string& variant,
                                     bool allowExe,
                                     std::string& url, long long& size,
                                     std::string& error)
{
    const std::string cmd =
        "$ErrorActionPreference='Stop';"
        "[Net.ServicePointManager]::SecurityProtocol=[Net.SecurityProtocolType]::Tls12;"
        "$r=Invoke-RestMethod -TimeoutSec 30 -Uri 'https://api.github.com/repos/" + repo
        + "/releases/latest';"
        "if(-not $r){throw 'empty response'};"
        "$r.assets | Select-Object name,browser_download_url,size | ConvertTo-Json -Compress";
    hci::exec::ProcessResult r;
    if (!hci::exec::runProcess(
            {"powershell", "-NoProfile", "-NonInteractive",
             "-ExecutionPolicy", "Bypass", "-Command", cmd},
            60000, r)) {
        error = "powerShell API request failed to start";
        return false;
    }
    if (r.exitCode != 0) {
        error = r.output.empty() ? "powerShell API request failed"
                                 : r.output.substr(0, (std::min<size_t>)(r.output.size(), 300));
        return false;
    }
    nlohmann::json assets = nlohmann::json::parse(r.output, nullptr, false);
    if (assets.is_discarded()) {
        error = "powerShell API: unexpected payload";
        return false;
    }
    if (assets.is_object()) assets = nlohmann::json::array({assets});
    if (!assets.is_array()) {
        error = "powerShell API: unexpected payload";
        return false;
    }
    std::string upPattern = variant;
    for (auto& c : upPattern)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    for (auto& a : assets) {
        std::string name = a.value("name", "");
        std::string upName = name;
        for (auto& c : upName)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (upName.find(upPattern) == std::string::npos) continue;
        if (upName.find("64-BIT") == std::string::npos) continue;
        bool zipMatch = upName.rfind(".ZIP") == upName.size() - 4 ||
                        upName.rfind(".7Z.EXE") == upName.size() - 7;
        bool exeMatch = allowExe &&
                        upName.rfind(".EXE") == upName.size() - 4 &&
                        upName.rfind(".7Z.EXE") != upName.size() - 7;
        if (zipMatch || exeMatch) {
            url = a.value("browser_download_url", "");
            size = a.value("size", -1LL);
            if (url.empty()) {
                error = "powerShell API: empty asset url";
                return false;
            }
            return true;
        }
    }
    error = "GitHub API: no matching asset for '" + variant + "'";
    return false;
}

} // namespace

bool resolveGitHubAsset(const std::string& repo, const std::string& variant,
                        bool allowExe, std::string& url, long long& size,
                        std::string& error)
{
    url.clear();
    size = -1;
    try {
        cpr::Response r = cpr::Get(
            cpr::Url{"https://api.github.com/repos/" + repo + "/releases/latest"},
            cpr::Header{{"Accept", "application/vnd.github+json"},
                        {"User-Agent", "hci/1.0"},
                        {"X-GitHub-Api-Version", "2022-11-28"}},
            cpr::Timeout{20000});
        if (r.status_code != 200) {
            throw std::runtime_error("GitHub API HTTP " + std::to_string(r.status_code));
        }
        nlohmann::json j = nlohmann::json::parse(r.text, nullptr, false);
        if (j.is_discarded() || !j.contains("assets")) {
            throw std::runtime_error("GitHub API: unexpected payload");
        }
        std::string upPattern = variant;
        for (auto& c : upPattern)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        for (auto& a : j["assets"]) {
            std::string name = a.value("name", "");
            std::string upName = name;
            for (auto& c : upName)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (upName.find(upPattern) == std::string::npos) continue;
            if (upName.find("64-BIT") == std::string::npos) continue;
            bool zipMatch = upName.rfind(".ZIP") == upName.size() - 4 ||
                            upName.rfind(".7Z.EXE") == upName.size() - 7;
            bool exeMatch = allowExe &&
                            upName.rfind(".EXE") == upName.size() - 4 &&
                            upName.rfind(".7Z.EXE") != upName.size() - 7;
            if (zipMatch || exeMatch) {
                url = a.value("browser_download_url", "");
                size = a.value("size", -1LL);
                break;
            }
        }
        if (url.empty()) {
            throw std::runtime_error("GitHub API: no matching asset for '"
                + variant + "'");
        }
        return true;
    } catch (const std::exception& e) {
        error = std::string("GitHub API request failed: ") + e.what();
    }
    std::string psError;
    if (resolveGitHubAssetViaPowerShell(repo, variant, allowExe, url, size, psError))
        return true;
    error += "; fallback: " + psError;
    return false;
}

bool httpDownload(const std::string& url, const std::string& dest, int threads,
                  long long maxSeconds, DownloadProgress progress,
                  std::string& error)
{
    if (dest.empty()) {
        error = "download requires a destination file";
        return false;
    }
    const fs::path destPath = fs::u8path(dest);
    std::error_code ec;
    if (destPath.has_parent_path()) {
        fs::create_directories(destPath.parent_path(), ec);
    }

    long long total = -1;
    bool ranges = false;
    {
        cpr::Session probe;
        probe.SetUrl(cpr::Url{url});
        probe.SetRedirect(cpr::Redirect{true});
        probe.SetConnectTimeout(cpr::ConnectTimeout{20000});
        probe.SetTimeout(cpr::Timeout{30000});
        cpr::Response head = probe.Head();
        if (head.status_code == 200 || head.status_code == 206) {
            total = parseHeaderSize(head.header["Content-Length"]);
            const std::string accept = head.header["Accept-Ranges"];
            ranges = accept.find("bytes") != std::string::npos;
        }
    }

    if (total <= 0 || !ranges) {
        // Probe with a one-byte range request (servers that reject HEAD).
        cpr::Session probe;
        probe.SetUrl(cpr::Url{url});
        probe.SetRedirect(cpr::Redirect{true});
        probe.SetConnectTimeout(cpr::ConnectTimeout{20000});
        probe.SetTimeout(cpr::Timeout{30000});
        probe.SetHeader(cpr::Header{{"Range", "bytes=0-0"}});
        cpr::Response r = probe.Get();
        if (r.status_code == 206) {
            ranges = true;
            const std::string contentRange = r.header["Content-Range"];
            const auto slash = contentRange.rfind('/');
            if (slash != std::string::npos)
                total = parseHeaderSize(contentRange.substr(slash + 1));
        }
    }

    int wanted = threads;
    if (wanted < 1) wanted = 4; // default segment count
    wanted = (std::min)(wanted, kMaxThreads);
    if (total > 0) {
        const long long maxBySize = static_cast<long long>(total / kMinSegmentBytes);
        if (maxBySize < wanted) wanted = static_cast<int>((std::max)(1LL, maxBySize));
    } else {
        wanted = 1;
    }
    if (!ranges && wanted > 1) wanted = 1;

    Log::Info(fmt("download: url={} dest={} size={} threads={} ranges={}",
                  url, dest, total, wanted, ranges ? "yes" : "no"));

    std::atomic<long long> aggregate{0};
    std::atomic<long long> reported{0};
    auto report = [&](long long delta) {
        const long long now = aggregate.fetch_add(delta) + delta;
        if (!progress) return;
        long long previous = reported.load();
        while (now - previous >= 256 * 1024) {
            if (reported.compare_exchange_weak(previous, now)) {
                progress(now, total);
                break;
            }
        }
    };

    if (wanted <= 1) {
        if (!transferToFile(url, destPath, false, 0, 0, maxSeconds,
                            [&](long long delta) { report(delta); }, error)) {
            removeQuiet(destPath);
            return false;
        }
        if (total > 0) {
            const auto size = fs::file_size(destPath, ec);
            if (ec || static_cast<long long>(size) != total) {
                error = "size mismatch: expected " + std::to_string(total)
                    + ", got " + std::to_string(static_cast<long long>(size));
                removeQuiet(destPath);
                return false;
            }
        }
        if (progress) progress(total > 0 ? total : aggregate.load(), total);
        return true;
    }

    std::vector<fs::path> parts;
    std::vector<std::thread> workers;
    std::atomic<int> failures{0};
    std::mutex errorMutex;
    std::string firstError;
    std::atomic<bool> rangeIgnored{false};

    const long long chunk = total / wanted;
    for (int i = 0; i < wanted; ++i) {
        const long long start = static_cast<long long>(i) * chunk;
        const long long end = (i == wanted - 1) ? total - 1 : (start + chunk - 1);
        fs::path part = destPath;
        part += ".part" + std::to_string(i);
        parts.push_back(part);
        workers.emplace_back([&, i, start, end, part]() {
            std::string partError;
            bool ok = transferToFile(url, part, true, start, end, maxSeconds,
                                     [&](long long delta) { report(delta); },
                                     partError);
            if (!ok) {
                if (partError.find("ignored the Range") != std::string::npos)
                    rangeIgnored.store(true);
                std::lock_guard<std::mutex> lock(errorMutex);
                if (firstError.empty())
                    firstError = "segment " + std::to_string(i) + ": " + partError;
                failures.fetch_add(1);
            }
        });
    }
    for (auto& worker : workers)
        if (worker.joinable()) worker.join();

    if (failures.load() == 0) {
        std::string mergeError;
        if (concatParts(destPath, parts, total, mergeError)) {
            for (const auto& part : parts) removeQuiet(part);
            if (progress) progress(total, total);
            return true;
        }
        firstError = mergeError;
    }
    for (const auto& part : parts) removeQuiet(part);

    if (rangeIgnored.load()) {
        Log::Warn("download: range requests ignored, falling back to single stream");
        aggregate.store(0);
        if (transferToFile(url, destPath, false, 0, 0, maxSeconds,
                           [&](long long delta) { report(delta); }, error)) {
            if (total > 0) {
                const auto size = fs::file_size(destPath, ec);
                if (ec || static_cast<long long>(size) != total) {
                    error = "size mismatch after fallback";
                    removeQuiet(destPath);
                    return false;
                }
            }
            if (progress) progress(aggregate.load(), total);
            return true;
        }
        return false;
    }

    removeQuiet(destPath);
    error = firstError.empty() ? "segmented download failed" : firstError;
    return false;
}

namespace {

std::string psQuote(const std::string& value)
{
    std::string out = "'";
    for (char c : value) {
        if (c == '\'') out += "''";
        else out += c;
    }
    out += "'";
    return out;
}

const char* psCommandPrefix()
{
    return "$ErrorActionPreference='Stop';"
           "[Net.ServicePointManager]::SecurityProtocol=[Net.SecurityProtocolType]::Tls12;";
}

#ifdef _WIN32
const char* psExecutable() { return "powershell"; }
#else
const char* psExecutable() { return "pwsh"; }
#endif

bool runPowerShell(const std::string& script, long long timeoutSeconds,
                   std::string& output, std::string& error)
{
    hci::exec::ProcessResult r;
    if (!hci::exec::runProcess(
            {psExecutable(), "-NoProfile", "-NonInteractive",
             "-ExecutionPolicy", "Bypass", "-Command", script},
            timeoutSeconds * 1000, r)) {
        error = "powerShell could not be started";
        return false;
    }
    output = r.output;
    if (r.exitCode != 0) {
        error = output.empty() ? "powerShell command failed"
                               : output.substr(0, (std::min<size_t>)(output.size(), 400));
        return false;
    }
    return true;
}

bool probeSizeAndRanges(const std::string& url, long long& total, bool& ranges,
                        std::string& error)
{
    total = -1;
    ranges = false;
    const std::string script = std::string(psCommandPrefix())
        + "$r=Invoke-WebRequest -UseBasicParsing -Method Head -Uri "
        + psQuote(url) + " -TimeoutSec 60;"
        + "$cl=$r.Headers['Content-Length'];$ar=$r.Headers['Accept-Ranges'];"
        + "Write-Output ($cl);Write-Output ($ar)";
    std::string output;
    std::string probeError;
    if (runPowerShell(script, 90, output, probeError)) {
        std::istringstream lines(output);
        std::string line;
        while (std::getline(lines, line)) {
            const auto first = line.find_first_not_of(" \t\r\n");
            const auto last = line.find_last_not_of(" \t\r\n");
            if (first == std::string::npos) continue;
            line = line.substr(first, last - first + 1);
            if (parseHeaderSize(line) > 0) {
                total = parseHeaderSize(line);
                ranges = true;
            }
        }
    }
    if (total > 0) return true;

    hci::exec::ProcessResult r;
    if (hci::exec::runProcess({"curl", "-sIL", "--max-time", "30", url},
                              40000, r) && r.exitCode == 0) {
        std::istringstream lines(r.output);
        std::string line;
        while (std::getline(lines, line)) {
            std::string lower = line;
            for (auto& c : lower)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower.rfind("content-length:", 0) == 0) {
                total = parseHeaderSize(line.substr(15));
            } else if (lower.rfind("accept-ranges:", 0) == 0) {
                ranges = lower.find("bytes") != std::string::npos;
            }
        }
    }
    if (total > 0) {
        ranges = true;
        return true;
    }
    error = probeError.empty() ? "could not determine remote size" : probeError;
    return false;
}
long long parseContentRangeTotal(const std::string& value)
{
    const auto slash = value.rfind('/');
    if (slash == std::string::npos) return -1;
    return parseHeaderSize(value.substr(slash + 1));
}

} // namespace

bool httpDownloadViaPowerShell(const std::string& url, const std::string& dest,
                               int threads, long long maxSeconds,
                               DownloadProgress progress, std::string& error)
{
    if (dest.empty()) {
        error = "download requires a destination file";
        return false;
    }
    const fs::path destPath = fs::u8path(dest);
    std::error_code ec;
    if (destPath.has_parent_path())
        fs::create_directories(destPath.parent_path(), ec);

    {
        std::string curlError;
        if (httpDownloadViaCurl(url, dest, threads, maxSeconds, progress,
                                curlError))
            return true;
        Log::Info("curl download failed, falling back to PowerShell: "
                  + curlError);
    }

    long long total = -1;
    bool ranges = false;
    {
        std::string probeError;
        if (!probeSizeAndRanges(url, total, ranges, probeError))
            Log::Warn("powershell download probe failed: " + probeError);
        Log::Info(fmt("powershell download probe: url={} size={} ranges={}",
                      url, total, ranges ? "yes" : "no"));
    }

    int wanted = threads < 1 ? 4 : (std::min)(threads, kMaxThreads);
    if (total > 0) {
        const long long maxBySize = total / kMinSegmentBytes;
        if (maxBySize < wanted)
            wanted = static_cast<int>((std::max)(1LL, maxBySize));
    } else {
        wanted = 1;
    }

    const long long perSegmentTimeout = 900;
    (void)maxSeconds;
    if (wanted <= 1) {
        const std::string script = std::string(psCommandPrefix())
            + "Invoke-WebRequest -UseBasicParsing -Uri " + psQuote(url)
            + " -OutFile " + psQuote(dest)
            + " -TimeoutSec 1800";
        std::string output;
        if (!runPowerShell(script, 1830, output, error)) {
            std::string curlError;
            if (httpDownloadViaCurl(url, dest, threads, maxSeconds, progress,
                                    curlError))
                return true;
            if (!curlError.empty()) error += "; curl: " + curlError;
            removeQuiet(destPath);
            return false;
        }
        if (total > 0) {
            const auto size = fs::file_size(destPath, ec);
            if (ec || static_cast<long long>(size) != total) {
                error = "size mismatch: expected " + std::to_string(total)
                    + ", got " + std::to_string(static_cast<long long>(size));
                removeQuiet(destPath);
                return false;
            }
        }
        if (progress) progress(total, total);
        return true;
    }

    Log::Info(fmt("powershell download: url={} size={} threads={}",
                  url, total, wanted));
    std::vector<fs::path> parts;
    std::vector<std::thread> workers;
    std::atomic<int> failures{0};
    std::atomic<long long> completed{0};
    std::mutex errorMutex;
    std::string firstError;
    const long long chunk = total / wanted;
    for (int i = 0; i < wanted; ++i) {
        const long long start = static_cast<long long>(i) * chunk;
        const long long end = (i == wanted - 1) ? total - 1 : start + chunk - 1;
        fs::path part = destPath;
        part += ".pspart" + std::to_string(i);
        parts.push_back(part);
        workers.emplace_back([&, start, end, part]() {
            const std::string script = std::string(psCommandPrefix())
                + "Invoke-WebRequest -UseBasicParsing -Uri " + psQuote(url)
                + " -Headers @{Range='bytes=" + std::to_string(start) + "-"
                + std::to_string(end) + "'}"
                + " -OutFile " + psQuote(part.u8string())
                + " -TimeoutSec " + std::to_string(perSegmentTimeout);
            std::string output;
            std::string partError;
            const bool ok = runPowerShell(script, perSegmentTimeout + 30,
                                          output, partError);
            std::error_code sizeError;
            const auto size = fs::file_size(part, sizeError);
            const bool sizeOk = !sizeError
                && static_cast<long long>(size) == (end - start + 1);
            if (!ok || !sizeOk) {
                std::lock_guard<std::mutex> lock(errorMutex);
                if (firstError.empty()) {
                    firstError = ok ? "segment size mismatch"
                                    : "segment failed: " + partError;
                }
                failures.fetch_add(1);
                return;
            }
            completed.fetch_add(end - start + 1);
            if (progress) progress(completed.load(), total);
        });
    }
    for (auto& worker : workers)
        if (worker.joinable()) worker.join();

    if (failures.load() == 0) {
        std::string mergeError;
        if (concatParts(destPath, parts, total, mergeError)) {
            for (const auto& part : parts) removeQuiet(part);
            if (progress) progress(total, total);
            return true;
        }
        firstError = mergeError;
    }
    for (const auto& part : parts) removeQuiet(part);
    removeQuiet(destPath);
    {
        std::string curlError;
        if (httpDownloadViaCurl(url, dest, threads, maxSeconds, progress,
                                curlError))
            return true;
        if (!curlError.empty()) error += "; curl: " + curlError;
    }
    error = firstError.empty() ? "powerShell segmented download failed" : firstError;
    return false;
}

bool httpDownloadViaCurl(const std::string& url, const std::string& dest,
                         int threads, long long maxSeconds,
                         DownloadProgress progress, std::string& error)
{
    if (dest.empty()) {
        error = "download requires a destination file";
        return false;
    }
    const fs::path destPath = fs::u8path(dest);
    std::error_code ec;
    if (destPath.has_parent_path())
        fs::create_directories(destPath.parent_path(), ec);

    std::vector<std::string> base{"curl", "-L", "--fail", "--silent", "--show-error"};
#ifdef _WIN32
    base.push_back("--ssl-no-revoke");
#endif

    long long total = -1;
    {
        std::vector<std::string> probe = base;
        probe.insert(probe.end(), {"-sIL", "--max-time", "30", url});
        hci::exec::ProcessResult r;
        if (hci::exec::runProcess(probe, 40000, r) && r.exitCode == 0) {
            std::istringstream lines(r.output);
            std::string line;
            while (std::getline(lines, line)) {
                std::string lower = line;
                for (auto& c : lower)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (lower.rfind("content-length:", 0) == 0)
                    total = parseHeaderSize(line.substr(15));
            }
        }
        Log::Info(fmt("curl download probe: url={} size={}", url, total));
    }

    int wanted = threads < 1 ? 4 : (std::min)(threads, kMaxThreads);
    if (total > 0) {
        const long long maxBySize = total / kMinSegmentBytes;
        if (maxBySize < wanted)
            wanted = static_cast<int>((std::max)(1LL, maxBySize));
    } else {
        wanted = 1;
    }
    const long long perSegmentTimeout = 900;
    (void)maxSeconds;

    if (wanted <= 1) {
        std::vector<std::string> cmd = base;
        cmd.insert(cmd.end(), {"--max-time", "3600", "--connect-timeout", "30",
                               "--speed-limit", "1024", "--speed-time", "120",
                               "-o", dest, url});
        hci::exec::ProcessResult r;
        if (!hci::exec::runProcess(cmd, perSegmentTimeout + 30 * 1000, r)
            || r.exitCode != 0) {
            removeQuiet(destPath);
            error = r.output.empty() ? "curl download failed"
                                     : r.output.substr(0, (std::min<size_t>)(r.output.size(), 400));
            return false;
        }
        if (total > 0) {
            const auto size = fs::file_size(destPath, ec);
            if (ec || static_cast<long long>(size) != total) {
                error = "size mismatch after curl download";
                removeQuiet(destPath);
                return false;
            }
        }
        if (progress) progress(total, total);
        return true;
    }

    Log::Info(fmt("curl download: url={} size={} threads={}", url, total, wanted));
    std::vector<fs::path> parts;
    std::vector<std::thread> workers;
    std::atomic<int> failures{0};
    std::atomic<long long> completed{0};
    std::mutex errorMutex;
    std::string firstError;
    const long long chunk = total / wanted;
    for (int i = 0; i < wanted; ++i) {
        const long long start = static_cast<long long>(i) * chunk;
        const long long end = (i == wanted - 1) ? total - 1 : start + chunk - 1;
        fs::path part = destPath;
        part += ".curlpart" + std::to_string(i);
        parts.push_back(part);
        workers.emplace_back([&, start, end, part]() {
            std::vector<std::string> cmd = base;
            cmd.insert(cmd.end(),
                {"--max-time", std::to_string(perSegmentTimeout),
                 "--connect-timeout", "30",
                 "--speed-limit", "1024", "--speed-time", "120",
                 "-r", std::to_string(start) + "-" + std::to_string(end),
                 "-o", part.u8string(), url});
            hci::exec::ProcessResult r;
            const bool launched = hci::exec::runProcess(
                cmd, perSegmentTimeout * 1000 + 30000, r);
            std::error_code sizeError;
            const auto size = fs::file_size(part, sizeError);
            const bool sizeOk = !sizeError
                && static_cast<long long>(size) == (end - start + 1);
            if (!launched || r.exitCode != 0 || !sizeOk) {
                std::lock_guard<std::mutex> lock(errorMutex);
                if (firstError.empty()) {
                    firstError = !launched ? "curl could not be started"
                        : (r.exitCode != 0
                            ? (r.output.empty() ? "curl segment failed"
                                                : r.output.substr(0, (std::min<size_t>)(r.output.size(), 300)))
                            : "segment size mismatch");
                }
                failures.fetch_add(1);
                return;
            }
            completed.fetch_add(end - start + 1);
            if (progress) progress(completed.load(), total);
        });
    }
    for (auto& worker : workers)
        if (worker.joinable()) worker.join();

    if (failures.load() == 0) {
        std::string mergeError;
        if (concatParts(destPath, parts, total, mergeError)) {
            for (const auto& part : parts) removeQuiet(part);
            if (progress) progress(total, total);
            return true;
        }
        firstError = mergeError;
    }
    for (const auto& part : parts) removeQuiet(part);
    removeQuiet(destPath);
    error = firstError.empty() ? "curl segmented download failed" : firstError;
    return false;
}

} // namespace download
} // namespace hci
