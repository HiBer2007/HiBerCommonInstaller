// hci::download implementation (built-in backends + chain runner).

#include "hci/download.h"
#include "hci/download_http.h"

#include "hci/exec.h"
#include "hci/log.h"

#include <cpr/cpr.h>
#include <nlohmann/json.hpp>

#include <cctype>
#include <filesystem>
#include <fstream>

namespace hci {
namespace download {

namespace fs = std::filesystem;

// ------------------------------------------------------------------
// Direct URL backend (cpr downloadFile).
// ------------------------------------------------------------------
class DirectBackend : public IDownloadBackend {
public:
    const char* name() const override { return "direct"; }
    bool supports(const DownloadRequest& req) const override
    {
        return !req.url.empty();
    }
    bool fetch(DownloadRequest& req, DownloadProgress progress,
               std::string& error) override
    {
        Log::Info(fmt("download backend 'direct': url={}", req.url));
        if (httpDownload(req.url, req.dest, req.threads, req.maxSeconds,
                         progress, error)) {
            return true;
        }
        std::string psError;
        if (httpDownloadViaPowerShell(req.url, req.dest, req.threads,
                                      req.maxSeconds, progress, psError)) {
            return true;
        }
        error += "; powershell: " + psError;
        return false;
    }
};

// ------------------------------------------------------------------
// GitHub release asset backend (API + asset download).
// ------------------------------------------------------------------
class GitHubBackend : public IDownloadBackend {
public:
    const char* name() const override { return "github"; }
    bool supports(const DownloadRequest& req) const override
    {
        return !req.asset.empty() && !req.variant.empty();
    }
    bool fetch(DownloadRequest& req, DownloadProgress progress,
               std::string& error) override
    {
        Log::Info(fmt("download backend 'github': repo={} variant={} exe={}",
                      req.asset, req.variant, req.allowExe ? "yes" : "no"));
        std::string url;
        long long size = -1;
        if (!resolveGitHubAsset(req.asset, req.variant, req.allowExe,
                                url, size, error)) {
            return false;
        }
        Log::Info(fmt("download backend 'github': asset={} size={}", url, size));
        if (httpDownload(url, req.dest, req.threads, req.maxSeconds,
                         progress, error)) {
            return true;
        }
        std::string psError;
        if (httpDownloadViaPowerShell(url, req.dest, req.threads,
                                      req.maxSeconds, progress, psError)) {
            return true;
        }
        error += "; powershell: " + psError;
        return false;
    }
};

// ------------------------------------------------------------------
// PowerShell backend (Invoke-WebRequest - a .NET/SChannel path that works
// where raw libcurl/OpenSSL handshakes fail; powershell on Windows, pwsh
// elsewhere).
// ------------------------------------------------------------------
class PowerShellBackend : public IDownloadBackend {
public:
    const char* name() const override { return "powershell"; }
    bool supports(const DownloadRequest& req) const override
    {
        return !req.url.empty();
    }
    bool fetch(DownloadRequest& req, DownloadProgress progress,
               std::string& error) override
    {
        if (req.dest.empty()) {
            error = "powershell backend requires dest";
            return false;
        }
        Log::Info(fmt("download backend 'powershell': url={} -> {}", req.url,
                      req.dest));
        return httpDownloadViaPowerShell(req.url, req.dest, req.threads,
                                         req.maxSeconds, progress, error);
    }
};

// ------------------------------------------------------------------
// curl backend (curl.exe, Windows 10+ ships it at C:\Windows\System32).
// ------------------------------------------------------------------
class CurlBackend : public IDownloadBackend {
public:
    const char* name() const override { return "curl"; }
    bool supports(const DownloadRequest& req) const override
    {
        return !req.url.empty();
    }
    bool fetch(DownloadRequest& req, DownloadProgress,
               std::string& error) override
    {
        if (req.dest.empty()) {
            error = "curl backend requires dest";
            return false;
        }
        Log::Info(fmt("download backend 'curl': url={} -> {}", req.url,
                      req.dest));
        hci::exec::ProcessResult r;
        if (!hci::exec::runProcess(
                {"curl", "-L", "--fail", "--show-error", "--silent",
                 "--connect-timeout", "20",
                 "--max-time", std::to_string(req.maxSeconds > 0 ? req.maxSeconds : 330),
                 "-o", req.dest, req.url},
                ((req.maxSeconds > 0 ? req.maxSeconds : 330) + 20) * 1000, r)) {
            error = "curl failed to start";
            return false;
        }
        if (r.exitCode != 0) {
            std::error_code ec;
            fs::remove(fs::u8path(req.dest), ec);
            error = r.output.empty()
                ? "curl failed (exit " + std::to_string(r.exitCode) + ")"
                : r.output.substr(0, r.output.size() < 400
                                        ? r.output.size() : 400);
            return false;
        }
        return true;
    }
};

// ------------------------------------------------------------------
// GitHub asset backend via PowerShell (SChannel): the cpr/libcurl TLS
// path is blocked on some networks ("GitHub API HTTP 0"), while Windows
// PowerShell resolves the release and downloads the asset reliably.
// ------------------------------------------------------------------
class GitHubPowerShellBackend : public IDownloadBackend {
public:
    const char* name() const override { return "github-ps"; }
    bool supports(const DownloadRequest& req) const override
    {
        return !req.asset.empty() && !req.variant.empty() && !req.dest.empty();
    }
    bool fetch(DownloadRequest& req, DownloadProgress progress,
               std::string& error) override
    {
        Log::Info(fmt("download backend 'github-ps': repo={} variant={}",
                      req.asset, req.variant));
        std::string url;
        long long size = -1;
        if (!resolveGitHubAsset(req.asset, req.variant, req.allowExe,
                                url, size, error)) {
            return false;
        }
        return httpDownloadViaPowerShell(url, req.dest, req.threads,
                                         req.maxSeconds, progress, error);
    }
};

std::shared_ptr<IDownloadBackend> makeGitHubPowerShellBackend()
{
    return std::make_shared<GitHubPowerShellBackend>();
}

std::shared_ptr<IDownloadBackend> makeDirectBackend()
{
    return std::make_shared<DirectBackend>();
}

std::shared_ptr<IDownloadBackend> makeGitHubBackend()
{
    return std::make_shared<GitHubBackend>();
}

std::shared_ptr<IDownloadBackend> makePowerShellBackend()
{
    return std::make_shared<PowerShellBackend>();
}

std::shared_ptr<IDownloadBackend> makeCurlBackend()
{
    return std::make_shared<CurlBackend>();
}

// ------------------------------------------------------------------
// Chain runner: built-in backends + extra (host/extension) backends.
// ------------------------------------------------------------------
DownloadResult runChain(const DownloadRequest& req,
                        const std::vector<std::string>& chain,
                        const std::vector<std::shared_ptr<IDownloadBackend>>& extra,
                        DownloadProgress progress)
{
    std::string chainDesc;
    for (size_t i = 0; i < chain.size(); ++i) {
        if (i) chainDesc += ",";
        chainDesc += chain[i];
    }
    Log::Info(fmt("download chain init: [{}{}], url={} asset={} package={}",
                  chainDesc,
                  extra.empty() ? "" : " +extension", req.url, req.asset,
                  req.package));

    std::vector<std::pair<std::string, std::shared_ptr<IDownloadBackend>>> pool;
    pool.emplace_back("direct", makeDirectBackend());
    pool.emplace_back("github", makeGitHubBackend());
    pool.emplace_back("github-ps", makeGitHubPowerShellBackend());
    pool.emplace_back("powershell", makePowerShellBackend());
    pool.emplace_back("curl", makeCurlBackend());
    for (auto& b : extra) {
        if (b) pool.emplace_back(b->name(), b);
    }

    std::string lastErr;
    for (const auto& name : chain) {
        const std::shared_ptr<IDownloadBackend>* found = nullptr;
        for (auto& p : pool) {
            if (p.first == name) { found = &p.second; break; }
        }
        if (!found) {
            lastErr = "unknown download backend: " + name;
            continue;
        }
        if (!(*found)->supports(req)) continue; // not applicable, try next
        DownloadResult res;
        res.backend = name;
        if ((*found)->fetch(const_cast<DownloadRequest&>(req), progress, res.error)) {
            res.ok = true;
            return res;
        }
        lastErr = res.error;
    }
    DownloadResult fail;
    fail.error = lastErr.empty() ? "no download backend matched the request"
                                 : lastErr;
    return fail;
}

} // namespace download
} // namespace hci