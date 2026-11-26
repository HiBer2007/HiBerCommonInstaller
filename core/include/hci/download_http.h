// hci::download - HTTP transport helpers (segmented / multi-thread download).
//
// Used by the built-in "direct" and "github" backends. The number of
// parallel connections is configurable (DownloadRequest::threads) and
// falls back to a single stream when the server does not support ranges.

#pragma once

#include <string>

#include "hci/download.h"

namespace hci {
namespace download {

// Resolves a GitHub release asset URL (latest release) without downloading.
// 'size' receives the asset size when the API reports it (-1 otherwise).
bool resolveGitHubAsset(const std::string& repo, const std::string& variant,
                        bool allowExe, std::string& url, long long& size,
                        std::string& error);

// Downloads 'url' to 'dest'. threads <= 1 or servers without range support
// use a single stream. maxSeconds <= 0 disables the total transfer timeout
// (a low-speed guard still aborts stalled transfers).
bool httpDownload(const std::string& url, const std::string& dest, int threads,
                  long long maxSeconds, DownloadProgress progress,
                  std::string& error);

// Same contract as httpDownload, but transfers through PowerShell + SChannel
// (one process per segment). Used where libcurl/OpenSSL TLS fails or the
// server/proxy only works with the Windows TLS stack.
bool httpDownloadViaPowerShell(const std::string& url, const std::string& dest,
                               int threads, long long maxSeconds,
                               DownloadProgress progress, std::string& error);

// Same contract, transfers through curl.exe with Range requests (one process
// per segment). Works with the Windows Schannel stack and avoids the
// restricted "Range" header that PowerShell 5.1 refuses to set.
bool httpDownloadViaCurl(const std::string& url, const std::string& dest,
                         int threads, long long maxSeconds,
                         DownloadProgress progress, std::string& error);

} // namespace download
} // namespace hci
