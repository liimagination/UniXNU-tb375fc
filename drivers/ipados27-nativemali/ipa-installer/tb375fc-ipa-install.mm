// TB375FC iPadOS 27.0.1 (24A446) Native On-Device IPA Installer Daemon (v20as)
// 1. Always forks a zero-idle-CPU resident loopback HTTP/1.1 installer daemon
//    listening on 127.0.0.1:8766 (GET /health, POST /install, GET /status/<jobId>)
//    so UniShelf and local tools can install 4K-signed .ipa packages natively
//    via InstallCoordination / MobileInstallation.
// 2. Preserves one-shot boot-time Wi-Fi HTTP (port 8765) sync for Stage 1
//    overlays and initial IPA batch installs when ALL_DONE / .bt-ready is missing,
//    plus a bounded 20s background check for UniShelf v20as updates.

#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <arpa/inet.h>
#include <atomic>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

static const char *kDaemonVersion = "v20at";
static const char *kDefaultHost = "10.220.214.162";
static const int kDefaultPort = 8765;
static const int kHttpDaemonPort = 8766;
static const char *kStageDir = "/private/var/mobile/tmp/tb375fc-install";
static const char *kMarkerDir = "/private/var/mobile/Library/Caches/tb375fc-ipa-installed-v2";
static const char *kUniShelfV20asMarker = "/private/var/mobile/Library/Caches/tb375fc-ipa-installed-v2/unishelf-v20as";
static const char *kLogPath = "/private/var/mobile/Library/Caches/tb375fc-ipa-install.log";
static const char *kSyncLockPath = "/private/var/mobile/tmp/tb375fc-ipa.lock";
static const char *kHttpLockPath = "/private/var/mobile/tmp/tb375fc-http8766.lock";
static const char *kRealWebInspectord = "/System/Cryptexes/App/usr/libexec/webinspectord.real";

static int gConsoleFd = -1;
static int gLogFd = -1;
static char gHost[128] = "10.220.214.162";
static int gPort = 8765;
static std::atomic<bool> gHttpLogReady{false};
static std::atomic<int> gHttpLogFailures{0};
static std::atomic<int> gActiveJobCount{0};
static std::atomic<bool> gBootSyncInstalling{false};

static NSLock *gInstallExecLock = nil;
static NSMutableDictionary<NSString *, NSMutableDictionary *> *gJobs = nil;
static NSMutableArray<NSString *> *gJobOrder = nil;
static uint64_t gNextJobSeq = 0;
static dispatch_queue_t gInstallQueue = nil;

static int connect_tcp(const char *host, int port, int timeout_ms);
static bool send_all(int fd, const char *buf, size_t len);

static double mono_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void post_http_log(const char *line, size_t len) {
    if (!gHttpLogReady.load(std::memory_order_acquire)) return;
    int fd = connect_tcp(gHost, gPort, 1200);
    if (fd < 0) {
        if (gHttpLogFailures.fetch_add(1) >= 2) {
            gHttpLogReady.store(false, std::memory_order_release);
        }
        return;
    }
    gHttpLogFailures.store(0);
    char hdr[256];
    int hlen = snprintf(hdr, sizeof(hdr),
        "POST /_log HTTP/1.0\r\nHost: %s:%d\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        gHost, gPort, len);
    if (hlen > 0 && hlen < (int)sizeof(hdr) && send_all(fd, hdr, (size_t)hlen)) {
        (void)send_all(fd, line, len);
    }
    close(fd);
}

static void log_line(const char *fmt, ...) {
    char msg[1536];
    char line[1700];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    int n = snprintf(line, sizeof(line), "[tb375fc-ipa %.1fs] %s\n", mono_now(), msg);
    if (n <= 0) return;
    if (n > (int)sizeof(line)) n = (int)sizeof(line);

    if (gConsoleFd >= 0) {
        (void)write(gConsoleFd, line, (size_t)n);
    }
    (void)write(STDERR_FILENO, line, (size_t)n);
    if (gLogFd >= 0) {
        (void)write(gLogFd, line, (size_t)n);
    }
    post_http_log(line, (size_t)n);
}

static void ensure_dir(const char *path, mode_t mode, uid_t uid, gid_t gid) {
    mkdir(path, mode);
    chmod(path, mode);
    if (uid != (uid_t)-1) {
        chown(path, uid, gid);
    }
}

static const char *active_stage_dir(void) {
#ifdef TB375FC_HOST_TEST
    const char *env = getenv("TB375FC_TEST_STAGE_DIR");
    if (env && env[0]) return env;
#endif
    return kStageDir;
}

static int connect_tcp(const char *host, int port, int timeout_ms) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

#ifdef SO_NOSIGPIPE
    int nosig = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        close(fd);
        return -1;
    }

    int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (rc < 0) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) {
            close(fd);
            return -1;
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 || so_err != 0) {
            close(fd);
            return -1;
        }
    }

    fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    struct timeval tv;
    tv.tv_sec = 30;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int rcvbuf = 1 << 20;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    return fd;
}

static bool send_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = send(fd, buf + off, len - off, 0);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return false;
        }
        off += (size_t)w;
    }
    return true;
}

static NSData *http_get_small(const char *host, int port, const char *path, int timeout_ms) {
    int fd = connect_tcp(host, port, timeout_ms);
    if (fd < 0) return nil;

    char req[1024];
    int req_len = snprintf(req, sizeof(req),
        "GET %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
        path, host, port);
    if (req_len <= 0 || req_len >= (int)sizeof(req) || !send_all(fd, req, (size_t)req_len)) {
        close(fd);
        return nil;
    }

    NSMutableData *raw = [NSMutableData dataWithCapacity:16384];
    uint8_t buf[8192];
    for (;;) {
        ssize_t r = recv(fd, buf, sizeof(buf), 0);
        if (r > 0) {
            [raw appendBytes:buf length:(NSUInteger)r];
            if (raw.length > (4 << 20)) break;
        } else if (r == 0) {
            break;
        } else {
            if (errno == EINTR) continue;
            close(fd);
            return nil;
        }
    }
    close(fd);

    const uint8_t *bytes = (const uint8_t *)raw.bytes;
    NSUInteger len = raw.length;
    if (len < 16 || memcmp(bytes, "HTTP/1.", 7) != 0) return nil;
    const char *sp = (const char *)memchr(bytes, ' ', MIN((NSUInteger)32, len));
    if (!sp || atoi(sp + 1) != 200) return nil;

    const uint8_t *sep = NULL;
    for (NSUInteger i = 0; i + 3 < len; i++) {
        if (bytes[i] == '\r' && bytes[i + 1] == '\n' && bytes[i + 2] == '\r' && bytes[i + 3] == '\n') {
            sep = bytes + i + 4;
            break;
        }
    }
    if (!sep) return nil;
    return [NSData dataWithBytes:sep length:(NSUInteger)((bytes + len) - sep)];
}

static bool http_download_file(const char *host, int port, const char *url_path,
                               const char *dst_path, uint64_t expected_bytes,
                               const char *expected_sha256,
                               char *out_sha256_hex = NULL) {
    char part_path[1024];
    snprintf(part_path, sizeof(part_path), "%s.part", dst_path);
    unlink(part_path);
    unlink(dst_path);

    int sock = connect_tcp(host, port, 8000);
    if (sock < 0) {
        log_line("HTTP connect failed to %s:%d (errno=%d)", host, port, errno);
        return false;
    }

    char req[2048];
    int req_len = snprintf(req, sizeof(req),
        "GET %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
        url_path, host, port);
    if (req_len <= 0 || req_len >= (int)sizeof(req) || !send_all(sock, req, (size_t)req_len)) {
        log_line("HTTP send failed (errno=%d)", errno);
        close(sock);
        return false;
    }

    int out_fd = open(part_path, O_CREAT | O_WRONLY | O_TRUNC, 0666);
    if (out_fd < 0) {
        log_line("open(%s) failed errno=%d", part_path, errno);
        close(sock);
        return false;
    }

    const size_t kBufSz = 512 * 1024;
    uint8_t *buf = (uint8_t *)malloc(kBufSz);
    if (!buf) {
        close(out_fd);
        close(sock);
        unlink(part_path);
        return false;
    }

    // Parse HTTP header first
    char hdr[8192];
    size_t hdr_len = 0;
    size_t body_start = 0;
    bool got_hdr = false;
    while (!got_hdr && hdr_len < sizeof(hdr)) {
        ssize_t r = recv(sock, hdr + hdr_len, sizeof(hdr) - hdr_len, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            break;
        }
        hdr_len += (size_t)r;
        for (size_t i = 0; i + 3 < hdr_len; i++) {
            if (hdr[i] == '\r' && hdr[i + 1] == '\n' && hdr[i + 2] == '\r' && hdr[i + 3] == '\n') {
                body_start = i + 4;
                got_hdr = true;
                break;
            }
        }
    }

    if (!got_hdr || hdr_len < 12 || memcmp(hdr, "HTTP/1.", 7) != 0) {
        log_line("Bad HTTP response header for %s", url_path);
        free(buf);
        close(out_fd);
        close(sock);
        unlink(part_path);
        return false;
    }
    const char *sp = (const char *)memchr(hdr, ' ', 32);
    int code = sp ? atoi(sp + 1) : 0;
    if (code != 200) {
        log_line("HTTP status %d for %s", code, url_path);
        free(buf);
        close(out_fd);
        close(sock);
        unlink(part_path);
        return false;
    }

    CC_SHA256_CTX sha;
    CC_SHA256_Init(&sha);
    uint64_t total = 0;
    uint64_t next_log = 100ULL * 1024 * 1024;
    double t0 = mono_now();

    auto write_chunk = [&](const uint8_t *p, size_t n) -> bool {
        if (n == 0) return true;
        CC_SHA256_Update(&sha, p, (CC_LONG)n);
        size_t off = 0;
        while (off < n) {
            ssize_t w = write(out_fd, p + off, n - off);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                return false;
            }
            off += (size_t)w;
        }
        total += n;
        return true;
    };

    bool ok = true;
    if (hdr_len > body_start) {
        ok = write_chunk((const uint8_t *)(hdr + body_start), hdr_len - body_start);
    }

    while (ok) {
        ssize_t r = recv(sock, buf, kBufSz, 0);
        if (r > 0) {
            if (!write_chunk(buf, (size_t)r)) {
                log_line("write(%s) failed errno=%d at %llu B", part_path, errno, (unsigned long long)total);
                ok = false;
                break;
            }
            if (total >= next_log) {
                double dt = mono_now() - t0;
                double mbps = dt > 0.01 ? ((double)total / 1048576.0) / dt : 0.0;
                double pct = expected_bytes ? (100.0 * (double)total / (double)expected_bytes) : 0.0;
                log_line("  dl %s: %.1f / %.1f MiB (%.0f%%, %.1f MiB/s)",
                         url_path, (double)total / 1048576.0, (double)expected_bytes / 1048576.0, pct, mbps);
                next_log += 200ULL * 1024 * 1024;
            }
        } else if (r == 0) {
            break;
        } else {
            if (errno == EINTR) continue;
            log_line("recv failed errno=%d at %llu / %llu B", errno, (unsigned long long)total, (unsigned long long)expected_bytes);
            ok = false;
            break;
        }
    }

    free(buf);
    close(sock);
    if (ok) {
        fsync(out_fd);
    }
    close(out_fd);

    if (!ok || total == 0 || (expected_bytes > 0 && total != expected_bytes)) {
        log_line("Size mismatch for %s: got %llu expected %llu",
                 url_path, (unsigned long long)total, (unsigned long long)expected_bytes);
        unlink(part_path);
        return false;
    }

    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &sha);
    char hex[65];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    hex[64] = '\0';
    if (out_sha256_hex) {
        memcpy(out_sha256_hex, hex, 65);
    }

    if (expected_sha256 && expected_sha256[0] && strcasecmp(hex, expected_sha256) != 0) {
        log_line("SHA256 mismatch for %s: got %.16s expected %.16s", url_path, hex, expected_sha256);
        unlink(part_path);
        return false;
    }

    if (rename(part_path, dst_path) != 0) {
        log_line("rename(%s -> %s) failed errno=%d", part_path, dst_path, errno);
        unlink(part_path);
        return false;
    }
    chmod(dst_path, 0666);
    chown(dst_path, 501, 501);

    double dt = mono_now() - t0;
    double mbps = dt > 0.01 ? ((double)total / 1048576.0) / dt : 0.0;
    log_line("  downloaded OK: %.1f MiB in %.1fs (%.1f MiB/s) sha256=%.16s",
             (double)total / 1048576.0, dt, mbps, hex);
    return true;
}

// MARK: - File Copy, SHA-256, URL Download & ZIP Info.plist Helpers

static bool copy_file_with_sha256(const char *src_path, const char *dst_path,
                                  char out_sha256_hex[65], uint64_t *out_bytes,
                                  NSString **outErrMsg) {
    char part_path[1024];
    snprintf(part_path, sizeof(part_path), "%s.part", dst_path);
    unlink(part_path);
    unlink(dst_path);

    int in_fd = open(src_path, O_RDONLY);
    if (in_fd < 0) {
        if (outErrMsg) *outErrMsg = [NSString stringWithFormat:@"Cannot open localPath (%s): %s", src_path, strerror(errno)];
        return false;
    }

    int out_fd = open(part_path, O_CREAT | O_WRONLY | O_TRUNC, 0666);
    if (out_fd < 0) {
        int e = errno;
        close(in_fd);
        if (outErrMsg) *outErrMsg = [NSString stringWithFormat:@"Cannot create staging file: %s", strerror(e)];
        return false;
    }

    const size_t kBufSz = 512 * 1024;
    uint8_t *buf = (uint8_t *)malloc(kBufSz);
    if (!buf) {
        close(in_fd);
        close(out_fd);
        unlink(part_path);
        if (outErrMsg) *outErrMsg = @"Out of memory while staging .ipa";
        return false;
    }

    CC_SHA256_CTX sha;
    CC_SHA256_Init(&sha);
    uint64_t total = 0;
    bool ok = true;

    for (;;) {
        ssize_t r = read(in_fd, buf, kBufSz);
        if (r > 0) {
            CC_SHA256_Update(&sha, buf, (CC_LONG)r);
            size_t off = 0;
            while (off < (size_t)r) {
                ssize_t w = write(out_fd, buf + off, (size_t)r - off);
                if (w <= 0) {
                    if (w < 0 && errno == EINTR) continue;
                    if (outErrMsg) *outErrMsg = [NSString stringWithFormat:@"Write error while staging .ipa: %s", strerror(errno)];
                    ok = false;
                    break;
                }
                off += (size_t)w;
            }
            if (!ok) break;
            total += (uint64_t)r;
        } else if (r == 0) {
            break;
        } else {
            if (errno == EINTR) continue;
            if (outErrMsg) *outErrMsg = [NSString stringWithFormat:@"Read error on localPath: %s", strerror(errno)];
            ok = false;
            break;
        }
    }

    free(buf);
    close(in_fd);
    if (ok) fsync(out_fd);
    close(out_fd);

    if (!ok || total == 0) {
        unlink(part_path);
        if (ok && total == 0 && outErrMsg) *outErrMsg = @"Source .ipa file is empty (0 bytes)";
        return false;
    }

    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &sha);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        snprintf(out_sha256_hex + i * 2, 3, "%02x", digest[i]);
    }
    out_sha256_hex[64] = '\0';
    if (out_bytes) *out_bytes = total;

    if (rename(part_path, dst_path) != 0) {
        int e = errno;
        unlink(part_path);
        if (outErrMsg) *outErrMsg = [NSString stringWithFormat:@"Failed to finalize staged .ipa: %s", strerror(e)];
        return false;
    }
    chmod(dst_path, 0666);
    chown(dst_path, 501, 501);
    return true;
}

static bool compute_file_sha256(const char *path, char out_hex[65]) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    const size_t kBufSz = 256 * 1024;
    uint8_t *buf = (uint8_t *)malloc(kBufSz);
    if (!buf) { close(fd); return false; }

    CC_SHA256_CTX sha;
    CC_SHA256_Init(&sha);
    bool ok = true;
    for (;;) {
        ssize_t r = read(fd, buf, kBufSz);
        if (r > 0) {
            CC_SHA256_Update(&sha, buf, (CC_LONG)r);
        } else if (r == 0) {
            break;
        } else {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
    }
    free(buf);
    close(fd);
    if (!ok) return false;

    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &sha);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        snprintf(out_hex + i * 2, 3, "%02x", digest[i]);
    }
    out_hex[64] = '\0';
    return true;
}

static bool check_zip_magic(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    uint8_t magic[4] = {0};
    ssize_t r = read(fd, magic, sizeof(magic));
    close(fd);
    return (r == 4 && magic[0] == 'P' && magic[1] == 'K' && magic[2] == 0x03 && magic[3] == 0x04);
}

static bool download_via_nsurlsession(NSURL *url, NSString *dstPath, NSString **outErrMsg) {
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = 30.0;
    cfg.timeoutIntervalForResource = 600.0;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg];

    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block BOOL ok = NO;
    __block NSString *errText = nil;

    NSURLSessionDownloadTask *task = [session downloadTaskWithURL:url
        completionHandler:^(NSURL *location, NSURLResponse *response, NSError *error) {
            if (error) {
                errText = [NSString stringWithFormat:@"Download error: %@", error.localizedDescription];
                dispatch_semaphore_signal(sem);
                return;
            }
            if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
                NSInteger code = ((NSHTTPURLResponse *)response).statusCode;
                if (code < 200 || code > 299) {
                    errText = [NSString stringWithFormat:@"Download HTTP status %ld", (long)code];
                    dispatch_semaphore_signal(sem);
                    return;
                }
            }
            if (!location) {
                errText = @"Download produced no temporary file";
                dispatch_semaphore_signal(sem);
                return;
            }
            NSFileManager *fm = [NSFileManager defaultManager];
            [fm removeItemAtPath:dstPath error:nil];
            NSError *mvErr = nil;
            if ([fm moveItemAtURL:location toURL:[NSURL fileURLWithPath:dstPath] error:&mvErr]) {
                chmod(dstPath.UTF8String, 0666);
                chown(dstPath.UTF8String, 501, 501);
                ok = YES;
            } else {
                errText = [NSString stringWithFormat:@"Failed moving downloaded file: %@", mvErr.localizedDescription ?: @"unknown"];
            }
            dispatch_semaphore_signal(sem);
        }];
    [task resume];

    long timedOut = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(600LL * NSEC_PER_SEC)));
    [session finishTasksAndInvalidate];
    if (timedOut != 0) {
        [task cancel];
        if (outErrMsg) *outErrMsg = @"Download timed out after 600s";
        return false;
    }
    if (!ok && outErrMsg) *outErrMsg = errText ?: @"Download failed";
    return ok ? true : false;
}

static bool download_url_to_file(NSString *urlString, NSString *dstPath,
                                 char out_sha256_hex[65], bool *outHaveSha,
                                 NSString **outErrMsg) {
    *outHaveSha = false;
    NSURL *url = [NSURL URLWithString:urlString];
    NSURLComponents *comps = [NSURLComponents componentsWithString:urlString];
    if (!url || !comps || !comps.scheme || !comps.host) {
        if (outErrMsg) *outErrMsg = [NSString stringWithFormat:@"Invalid download URL: %@", urlString];
        return false;
    }
    NSString *scheme = comps.scheme.lowercaseString;
    if (![scheme isEqualToString:@"http"] && ![scheme isEqualToString:@"https"]) {
        if (outErrMsg) *outErrMsg = [NSString stringWithFormat:@"Unsupported URL scheme: %@", scheme];
        return false;
    }

    // Fast path for http://<IPv4>[:port]/... (e.g. 127.0.0.1 LocalOTAServer or LAN Mac)
    struct in_addr ipv4_test;
    if ([scheme isEqualToString:@"http"] && inet_pton(AF_INET, comps.host.UTF8String, &ipv4_test) == 1) {
        int port = comps.port ? comps.port.intValue : 80;
        NSString *pathPart = comps.percentEncodedPath.length > 0 ? comps.percentEncodedPath : @"/";
        if (comps.percentEncodedQuery.length > 0) {
            pathPart = [NSString stringWithFormat:@"%@?%@", pathPart, comps.percentEncodedQuery];
        }
        if (http_download_file(comps.host.UTF8String, port, pathPart.UTF8String,
                               dstPath.UTF8String, 0, "", out_sha256_hex)) {
            *outHaveSha = true;
            return true;
        }
        // Fall through to NSURLSession (e.g. if server returned 302 redirect or chunked encoding)
        log_line("  raw HTTP fetch failed for %s, retrying via NSURLSession...", urlString.UTF8String);
    }

    if (!download_via_nsurlsession(url, dstPath, outErrMsg)) {
        return false;
    }
    return true;
}

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p) {
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

static bool pread_full(int fd, void *buf, size_t len, off_t off) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t r = pread(fd, p + done, len - done, off + (off_t)done);
        if (r > 0) {
            done += (size_t)r;
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

static bool is_top_level_app_info_plist(const char *name, size_t len) {
    static const char kPrefix[] = "Payload/";
    static const char kSuffix[] = ".app/Info.plist";
    const size_t preLen = sizeof(kPrefix) - 1;
    const size_t sufLen = sizeof(kSuffix) - 1;
    if (len <= preLen + sufLen) return false;
    if (memcmp(name, kPrefix, preLen) != 0) return false;
    if (memcmp(name + (len - sufLen), kSuffix, sufLen) != 0) return false;
    // Ensure no '/' inside the <AppName> segment (avoids PlugIns/*.appex/Info.plist etc.)
    for (size_t i = preLen; i < len - sufLen; i++) {
        if (name[i] == '/') return false;
    }
    return true;
}

static NSData *inflate_raw_deflate(const uint8_t *src, size_t srcLen, size_t expectedHint) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    zs.next_in = (Bytef *)src;
    zs.avail_in = (uInt)srcLen;
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
        return nil;
    }

    const size_t kMaxOut = 16 * 1024 * 1024;
    size_t cap = expectedHint > 0 && expectedHint < kMaxOut ? expectedHint : 65536;
    if (cap < 4096) cap = 4096;
    NSMutableData *out = [NSMutableData dataWithLength:cap];
    size_t totalOut = 0;

    int ret = Z_OK;
    while (ret != Z_STREAM_END) {
        if (totalOut >= out.length) {
            size_t nextCap = out.length * 2;
            if (nextCap > kMaxOut) nextCap = kMaxOut;
            if (nextCap <= out.length) {
                inflateEnd(&zs);
                return nil;
            }
            out.length = nextCap;
        }
        zs.next_out = (Bytef *)out.mutableBytes + totalOut;
        zs.avail_out = (uInt)(out.length - totalOut);
        ret = inflate(&zs, Z_NO_FLUSH);
        totalOut = (size_t)zs.total_out;
        if (ret != Z_OK && ret != Z_STREAM_END) {
            inflateEnd(&zs);
            return nil;
        }
        if (zs.avail_in == 0 && ret != Z_STREAM_END && zs.avail_out > 0) {
            break;
        }
    }
    inflateEnd(&zs);
    if (ret != Z_STREAM_END) return nil;
    out.length = totalOut;
    return out;
}

static NSDictionary *extract_ipa_info_plist(NSString *ipaPath) {
    int fd = open(ipaPath.UTF8String, O_RDONLY);
    if (fd < 0) return nil;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 22) {
        close(fd);
        return nil;
    }
    uint64_t fileSize = (uint64_t)st.st_size;

    // Locate EOCD in last min(fileSize, 65557) bytes
    size_t tailLen = (size_t)(fileSize < 65557ULL ? fileSize : 65557ULL);
    uint64_t tailOff = fileSize - tailLen;
    uint8_t *tail = (uint8_t *)malloc(tailLen);
    if (!tail) { close(fd); return nil; }
    if (!pread_full(fd, tail, tailLen, (off_t)tailOff)) {
        free(tail);
        close(fd);
        return nil;
    }

    ssize_t eocdIdx = -1;
    for (ssize_t i = (ssize_t)tailLen - 22; i >= 0; i--) {
        if (read_le32(tail + i) == 0x06054b50U) {
            uint16_t commentLen = read_le16(tail + i + 20);
            if ((size_t)i + 22 + commentLen == tailLen) {
                eocdIdx = i;
                break;
            }
        }
    }
    if (eocdIdx < 0) {
        free(tail);
        close(fd);
        return nil;
    }

    uint64_t eocdFilePos = tailOff + (uint64_t)eocdIdx;
    uint64_t cdSize = read_le32(tail + eocdIdx + 12);
    uint64_t cdOffset = read_le32(tail + eocdIdx + 16);
    uint64_t totalEntries = read_le16(tail + eocdIdx + 10);
    free(tail);

    // Handle ZIP64 EOCD if needed
    if (cdSize == 0xFFFFFFFFULL || cdOffset == 0xFFFFFFFFULL || totalEntries == 0xFFFFULL) {
        if (eocdFilePos >= 20) {
            uint8_t loc[20];
            if (pread_full(fd, loc, sizeof(loc), (off_t)(eocdFilePos - 20)) &&
                read_le32(loc) == 0x07064b50U) {
                uint64_t z64Off = read_le64(loc + 8);
                uint8_t z64[56];
                if (z64Off + sizeof(z64) <= fileSize &&
                    pread_full(fd, z64, sizeof(z64), (off_t)z64Off) &&
                    read_le32(z64) == 0x06064b50U) {
                    totalEntries = read_le64(z64 + 32);
                    cdSize = read_le64(z64 + 40);
                    cdOffset = read_le64(z64 + 48);
                }
            }
        }
    }

    if (cdOffset >= fileSize || cdSize == 0 || cdSize > fileSize - cdOffset || cdSize > (64ULL << 20)) {
        close(fd);
        return nil;
    }

    uint8_t *cd = (uint8_t *)malloc((size_t)cdSize);
    if (!cd) { close(fd); return nil; }
    if (!pread_full(fd, cd, (size_t)cdSize, (off_t)cdOffset)) {
        free(cd);
        close(fd);
        return nil;
    }

    NSDictionary *result = nil;
    size_t pos = 0;
    while (pos + 46 <= (size_t)cdSize) {
        if (read_le32(cd + pos) != 0x02014b50U) break;
        uint16_t method = read_le16(cd + pos + 10);
        uint64_t compSize = read_le32(cd + pos + 20);
        uint64_t uncompSize = read_le32(cd + pos + 24);
        uint16_t nameLen = read_le16(cd + pos + 28);
        uint16_t extraLen = read_le16(cd + pos + 30);
        uint16_t commentLen = read_le16(cd + pos + 32);
        uint64_t localOff = read_le32(cd + pos + 42);

        size_t entryTotal = 46 + (size_t)nameLen + (size_t)extraLen + (size_t)commentLen;
        if (pos + entryTotal > (size_t)cdSize) break;

        const char *entryName = (const char *)(cd + pos + 46);
        if (is_top_level_app_info_plist(entryName, nameLen)) {
            // Check ZIP64 extra field if needed
            if (uncompSize == 0xFFFFFFFFULL || compSize == 0xFFFFFFFFULL || localOff == 0xFFFFFFFFULL) {
                const uint8_t *ex = cd + pos + 46 + nameLen;
                size_t epos = 0;
                while (epos + 4 <= extraLen) {
                    uint16_t hid = read_le16(ex + epos);
                    uint16_t hsz = read_le16(ex + epos + 2);
                    epos += 4;
                    if (epos + hsz > extraLen) break;
                    if (hid == 0x0001) {
                        size_t zpos = 0;
                        if (uncompSize == 0xFFFFFFFFULL && zpos + 8 <= hsz) { uncompSize = read_le64(ex + epos + zpos); zpos += 8; }
                        if (compSize == 0xFFFFFFFFULL && zpos + 8 <= hsz) { compSize = read_le64(ex + epos + zpos); zpos += 8; }
                        if (localOff == 0xFFFFFFFFULL && zpos + 8 <= hsz) { localOff = read_le64(ex + epos + zpos); zpos += 8; }
                        break;
                    }
                    epos += hsz;
                }
            }

            if (compSize <= (16ULL << 20) && uncompSize <= (16ULL << 20) && localOff + 30 <= fileSize) {
                uint8_t lfh[30];
                if (pread_full(fd, lfh, sizeof(lfh), (off_t)localOff) &&
                    read_le32(lfh) == 0x04034b50U) {
                    uint16_t lfhNameLen = read_le16(lfh + 26);
                    uint16_t lfhExtraLen = read_le16(lfh + 28);
                    uint64_t dataOff = localOff + 30 + lfhNameLen + lfhExtraLen;
                    if (dataOff + compSize <= fileSize) {
                        uint8_t *compBuf = (uint8_t *)malloc((size_t)(compSize > 0 ? compSize : 1));
                        if (compBuf && pread_full(fd, compBuf, (size_t)compSize, (off_t)dataOff)) {
                            NSData *plistData = nil;
                            if (method == 0) {
                                plistData = [NSData dataWithBytes:compBuf length:(NSUInteger)compSize];
                            } else if (method == 8) {
                                plistData = inflate_raw_deflate(compBuf, (size_t)compSize, (size_t)uncompSize);
                            }
                            if (plistData.length > 0) {
                                id parsed = [NSPropertyListSerialization propertyListWithData:plistData
                                                                                      options:NSPropertyListImmutable
                                                                                       format:NULL
                                                                                        error:nil];
                                if ([parsed isKindOfClass:[NSDictionary class]]) {
                                    result = (NSDictionary *)parsed;
                                }
                            }
                        }
                        free(compBuf);
                    }
                }
            }
            break;
        }
        pos += entryTotal;
    }

    free(cd);
    close(fd);
    return result;
}

// MARK: - InstallCoordination / MobileInstallation SPI

static bool is_app_installed_ls(NSString *bundleID) {
    Class recCls = NSClassFromString(@"LSApplicationRecord");
    if (!recCls) return false;
    SEL sel = sel_registerName("initWithBundleIdentifier:allowPlaceholder:error:");
    if (![recCls instancesRespondToSelector:sel]) return false;
    NSError *err = nil;
    id obj = ((id (*)(id, SEL))objc_msgSend)(recCls, sel_registerName("alloc"));
    id rec = ((id (*)(id, SEL, NSString *, BOOL, NSError *__autoreleasing *))objc_msgSend)(
        obj, sel, bundleID, NO, &err);
    return (rec != nil);
}

static bool install_ipa_via_ix(NSString *ipaPath, NSString *bundleID, NSString *packageType, NSError **outErr) {
#ifdef TB375FC_HOST_TEST
    const char *simMode = getenv("TB375FC_TEST_INSTALL_MODE");
    if (simMode && strcmp(simMode, "sigfail") == 0) {
        if (outErr) {
            *outErr = [NSError errorWithDomain:@"MIInstallerErrorDomain"
                                          code:13
                                      userInfo:@{NSLocalizedDescriptionKey: @"Failed to verify code signature (simulated)"}];
        }
        return false;
    }
    log_line("  [HOST_TEST] simulated IX install OK (%s) for %s (%s)",
             packageType.UTF8String, bundleID.UTF8String, ipaPath.UTF8String);
    return true;
#else
    Class ixCls = NSClassFromString(@"IXAppInstallCoordinator");
    Class optCls = NSClassFromString(@"MIInstallOptions");
    if (!ixCls || !optCls) {
        log_line("Missing IXAppInstallCoordinator (%p) or MIInstallOptions (%p)", ixCls, optCls);
        if (outErr) {
            *outErr = [NSError errorWithDomain:@"TB375FCInstaller"
                                          code:-1
                                      userInfo:@{NSLocalizedDescriptionKey: @"IXAppInstallCoordinator or MIInstallOptions unavailable"}];
        }
        return false;
    }

    NSDictionary *legacyDict = @{
        @"PackageType": packageType,
        @"AllowInstallLocalProvisioned": @YES,
    };
    id optsAlloc = ((id (*)(id, SEL))objc_msgSend)(optCls, sel_registerName("alloc"));
    id opts = ((id (*)(id, SEL, NSDictionary *))objc_msgSend)(
        optsAlloc, sel_registerName("initWithLegacyOptionsDictionary:"), legacyDict);
    if (!opts) {
        log_line("MIInstallOptions initWithLegacyOptionsDictionary returned nil for %s", packageType.UTF8String);
        return false;
    }

    NSURL *url = [NSURL fileURLWithPath:ipaPath];
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block BOOL succeeded = NO;
    __block NSError *installErr = nil;
    __block NSString *lastStatus = nil;

    void (^progressBlock)(NSDictionary *) = ^(NSDictionary *info) {
        if (![info isKindOfClass:[NSDictionary class]]) return;
        NSString *st = [info[@"Status"] description];
        NSNumber *pct = info[@"PercentComplete"];
        if (st && (!lastStatus || ![st isEqualToString:lastStatus])) {
            lastStatus = [st copy];
            log_line("  [IX %s] %s (%d%%)", bundleID.UTF8String, st.UTF8String, pct ? pct.intValue : -1);
        }
    };

    void (^completionBlock)(id, NSError *) = ^(id result, NSError *error) {
        if (error) {
            installErr = error;
            succeeded = NO;
        } else {
            succeeded = YES;
        }
        dispatch_semaphore_signal(sem);
    };

    SEL installSel = sel_registerName("installApplication:consumeSource:options:legacyProgressBlock:completion:");
    if (![ixCls respondsToSelector:installSel]) {
        log_line("IXAppInstallCoordinator does not respond to installApplication:consumeSource:...");
        return false;
    }

    log_line("  invoking IXAppInstallCoordinator (%s) for %s ...", packageType.UTF8String, bundleID.UTF8String);
    ((void (*)(id, SEL, NSURL *, BOOL, id, void (^)(NSDictionary *), void (^)(id, NSError *)))objc_msgSend)(
        ixCls, installSel, url, NO, opts, progressBlock, completionBlock);

    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(600LL * NSEC_PER_SEC));
    long timedOut = dispatch_semaphore_wait(sem, deadline);
    if (timedOut != 0) {
        log_line("  IXAppInstallCoordinator TIMED OUT after 600s for %s!", bundleID.UTF8String);
        if (outErr) {
            *outErr = [NSError errorWithDomain:@"TB375FCInstaller"
                                          code:-2
                                      userInfo:@{NSLocalizedDescriptionKey: @"InstallCoordination timed out after 600s"}];
        }
        return false;
    }
    if (!succeeded) {
        if (outErr) *outErr = installErr;
        log_line("  IXAppInstallCoordinator FAILED (%s) for %s: domain=%s code=%ld desc=%s userInfo=%s",
                 packageType.UTF8String, bundleID.UTF8String,
                 installErr.domain.UTF8String ?: "nil",
                 (long)installErr.code,
                 installErr.localizedDescription.UTF8String ?: "nil",
                 installErr.userInfo.description.UTF8String ?: "nil");
        return false;
    }
    return true;
#endif
}

static bool install_ipa_via_ls_fallback(NSString *ipaPath, NSString *bundleID, NSError **outErr = NULL) {
#ifdef TB375FC_HOST_TEST
    if (outErr) {
        *outErr = [NSError errorWithDomain:@"LSApplicationWorkspace"
                                      code:-1
                                  userInfo:@{NSLocalizedDescriptionKey: @"LS fallback unavailable in host test"}];
    }
    return false;
#else
    Class wsCls = NSClassFromString(@"LSApplicationWorkspace");
    if (!wsCls || ![wsCls respondsToSelector:sel_registerName("defaultWorkspace")]) {
        log_line("  LSApplicationWorkspace unavailable");
        return false;
    }
    id ws = ((id (*)(id, SEL))objc_msgSend)(wsCls, sel_registerName("defaultWorkspace"));
    SEL sel = sel_registerName("installApplication:withOptions:error:");
    if (!ws || ![ws respondsToSelector:sel]) {
        log_line("  LSApplicationWorkspace missing installApplication:withOptions:error:");
        return false;
    }
    NSDictionary *opts = @{ @"CFBundleIdentifier": bundleID, @"ApplicationType": @"User" };
    NSError *err = nil;
    log_line("  invoking LSApplicationWorkspace installApplication:withOptions:error: for %s ...", bundleID.UTF8String);
    BOOL ok = ((BOOL (*)(id, SEL, NSURL *, NSDictionary *, NSError *__autoreleasing *))objc_msgSend)(
        ws, sel, [NSURL fileURLWithPath:ipaPath], opts, &err);
    if (!ok) {
        if (outErr) *outErr = err;
        log_line("  LSApplicationWorkspace FAILED: domain=%s code=%ld desc=%s",
                 err.domain.UTF8String ?: "nil", (long)err.code,
                 err.localizedDescription.UTF8String ?: "nil");
    }
    return ok ? true : false;
#endif
}

static bool install_ipa_serialized(NSString *ipaPath, NSString *bundleID, NSError **outErr) {
    [gInstallExecLock lock];
    NSError *err1 = nil;
    bool instOk = install_ipa_via_ix(ipaPath, bundleID, @"Developer", &err1);
    NSError *lsErr = nil;
    if (!instOk) {
        log_line("  retrying via LSApplicationWorkspace fallback ...");
        instOk = install_ipa_via_ls_fallback(ipaPath, bundleID, &lsErr);
    }
    NSError *err2 = nil;
    if (!instOk) {
        log_line("  retrying via IXAppInstallCoordinator (Customer) ...");
        instOk = install_ipa_via_ix(ipaPath, bundleID, @"Customer", &err2);
    }
    [gInstallExecLock unlock];
    if (!instOk && outErr) {
        *outErr = err1 ?: (err2 ?: lsErr);
    }
    return instOk;
}

// MARK: - Tar.gz Extraction (Stage 1 Overlays)

static void ensure_parents(const char *filepath) {
    char tmp[1024];
    strlcpy(tmp, filepath, sizeof(tmp));
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
}

static uint64_t parse_octal(const char *s, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && s[i]; i++) {
        if (s[i] >= '0' && s[i] <= '7') v = (v << 3) | (uint64_t)(s[i] - '0');
    }
    return v;
}

static bool extract_tar_gz_from_http(const char *host, int port, const char *urlPath,
                                     const char *dstRoot, const char *doneFlag, const char *label) {
    if (access(doneFlag, F_OK) == 0) {
        log_line("%s already installed at %s", label, dstRoot);
        return true;
    }
    log_line("Downloading %s (%s)...", label, urlPath);
    char tgzPath[512];
    snprintf(tgzPath, sizeof(tgzPath), "%s/%s.tar.gz", active_stage_dir(), label);
    if (!http_download_file(host, port, urlPath, tgzPath, 0, "")) {
        log_line("%s download failed!", label);
        return false;
    }
    gzFile gz = gzopen(tgzPath, "rb");
    if (!gz) {
        log_line("gzopen(%s) failed errno=%d", tgzPath, errno);
        unlink(tgzPath);
        return false;
    }
    mkdir(dstRoot, 0777);
    uint8_t hdr[512];
    uint8_t buf[65536];
    int extracted = 0;
    bool ok = true;
    while (gzread(gz, hdr, 512) == 512) {
        bool zero = true;
        for (int i = 0; i < 512; i++) if (hdr[i] != 0) { zero = false; break; }
        if (zero) break;
        char name[256] = {0};
        char prefix[156] = {0};
        memcpy(name, hdr, 100);
        memcpy(prefix, hdr + 345, 155);
        char rel[512];
        if (prefix[0]) snprintf(rel, sizeof(rel), "%s/%s", prefix, name);
        else strlcpy(rel, name, sizeof(rel));
        uint64_t fsz = parse_octal((const char *)hdr + 124, 12);
        mode_t fmode = (mode_t)parse_octal((const char *)hdr + 100, 8);
        if (fmode == 0) fmode = 0644;
        char typeflag = (char)hdr[156];
        uint64_t pad = (512 - (fsz % 512)) % 512;

        if ((typeflag == '0' || typeflag == '\0') && rel[0] != '/' && strstr(rel, "..") == NULL) {
            char full[1024];
            snprintf(full, sizeof(full), "%s/%s", dstRoot, rel);
            ensure_parents(full);
            char tmpf[1040];
            snprintf(tmpf, sizeof(tmpf), "%s.tmp", full);
            int fd = open(tmpf, O_CREAT | O_WRONLY | O_TRUNC, fmode & 0777);
            if (fd < 0) {
                log_line("%s open(%s) failed errno=%d", label, tmpf, errno);
                ok = false;
                break;
            }
            uint64_t rem = fsz;
            while (rem > 0) {
                size_t want = rem > sizeof(buf) ? sizeof(buf) : (size_t)rem;
                int got = gzread(gz, buf, (unsigned)want);
                if (got <= 0) { ok = false; break; }
                size_t off = 0;
                while (off < (size_t)got) {
                    ssize_t w = write(fd, buf + off, (size_t)got - off);
                    if (w <= 0) { ok = false; break; }
                    off += (size_t)w;
                }
                if (!ok) break;
                rem -= (uint64_t)got;
            }
            close(fd);
            if (!ok) { unlink(tmpf); break; }
            chmod(tmpf, fmode & 0777);
            rename(tmpf, full);
            extracted++;
        } else {
            uint64_t rem = fsz;
            while (rem > 0) {
                size_t want = rem > sizeof(buf) ? sizeof(buf) : (size_t)rem;
                if (gzread(gz, buf, (unsigned)want) <= 0) { ok = false; break; }
                rem -= want;
            }
            if (!ok) break;
        }
        if (pad > 0) {
            if (gzread(gz, buf, (unsigned)pad) != (int)pad) { ok = false; break; }
        }
    }
    gzclose(gz);
    unlink(tgzPath);
    if (ok && extracted > 0) {
        int df = open(doneFlag, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (df >= 0) { (void)write(df, "1\n", 2); close(df); }
        log_line("%s INSTALLED OK: %d files -> %s", label, extracted, dstRoot);
        return true;
    }
    log_line("%s extraction incomplete (ok=%d extracted=%d)", label, (int)ok, extracted);
    return false;
}

// MARK: - Loopback 127.0.0.1:8766 Local HTTP Installer Server

static NSString *json_string_field(NSDictionary *dict, NSString *key) {
    id v = dict[key];
    if ([v isKindOfClass:[NSString class]]) {
        return [(NSString *)v stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    }
    return @"";
}

static bool is_placeholder_bundle_id(NSString *bid) {
    if (bid.length == 0) return true;
    NSString *low = bid.lowercaseString;
    if ([low isEqualToString:@"unknown"] ||
        [low isEqualToString:@"placeholder"] ||
        [low isEqualToString:@"auto"] ||
        [low isEqualToString:@"com.unknown.app"] ||
        [low hasPrefix:@"unknown."]) {
        return true;
    }
    return false;
}

static NSString *normalize_local_path(NSString *rawPath) {
    if (rawPath.length == 0) return @"";
    if ([rawPath hasPrefix:@"file://"]) {
        NSURL *u = [NSURL URLWithString:rawPath];
        if (u && u.isFileURL && u.path.length > 0) {
            return u.path;
        }
    }
    return rawPath;
}

static bool error_looks_like_codesign_issue(NSError *err) {
    if (!err) return false;
    NSString *blob = [NSString stringWithFormat:@"%@ %ld %@ %@",
                      err.domain ?: @"",
                      (long)err.code,
                      err.localizedDescription ?: @"",
                      err.userInfo.description ?: @""].lowercaseString;
    NSArray<NSString *> *hints = @[
        @"signature", @"code sign", @"codesign", @"provision", @"entitlement",
        @"cdhash", @"trust", @"pagesize", @"page size", @"amfi",
        @"miinstallererrordomain", @"ixerror", @"verify", @"0xe8008"
    ];
    for (NSString *h in hints) {
        if ([blob containsString:h]) return true;
    }
    return false;
}

static void update_job(NSString *jobId, NSString *status, NSString *message,
                       NSString *bundleID = nil, NSString *name = nil, NSString *version = nil) {
    @synchronized(gJobs) {
        NSMutableDictionary *job = gJobs[jobId];
        if (!job) return;
        if (status) job[@"status"] = status;
        if (message) job[@"message"] = message;
        if (bundleID.length > 0) job[@"bundleIdentifier"] = bundleID;
        if (name.length > 0) job[@"name"] = name;
        if (version.length > 0) job[@"version"] = version;
    }
}

static void execute_install_job(NSString *jobId, NSDictionary *req) {
    @autoreleasepool {
        NSString *bundleID = json_string_field(req, @"bundleIdentifier");
        NSString *appName = json_string_field(req, @"name");
        NSString *version = json_string_field(req, @"version");
        NSString *localPath = normalize_local_path(json_string_field(req, @"localPath"));
        NSString *loopbackURL = json_string_field(req, @"loopbackPackageURL");
        NSString *downloadURL = json_string_field(req, @"downloadURL");
        NSString *expectedSha = json_string_field(req, @"sha256").lowercaseString;

        const char *stageDir = active_stage_dir();
        ensure_dir(stageDir, 0777, 501, 501);
        NSString *stagedPath = [NSString stringWithFormat:@"%s/local-%@.ipa", stageDir, jobId];
        unlink(stagedPath.UTF8String);

        auto finish_job = ^(NSString *finalStatus, NSString *msg, NSString *effBid, NSString *effName, NSString *effVer) {
            unlink(stagedPath.UTF8String);
            update_job(jobId, finalStatus, msg, effBid, effName, effVer);
            gActiveJobCount.fetch_sub(1);
        };

        log_line("[HTTP8766 %s] START bid=%s name=%s ver=%s local=%s",
                 jobId.UTF8String,
                 bundleID.UTF8String,
                 appName.UTF8String,
                 version.UTF8String,
                 localPath.length > 0 ? localPath.UTF8String : "(none)");

        update_job(jobId, @"staging", @"Staging .ipa package...");

        bool staged = false;
        bool haveSha = false;
        char computedSha[65] = {0};
        NSString *stageErr = nil;

        // 1. Prefer direct localPath copy (unsandboxed uid=501 can read UniShelf Documents directly)
        if (localPath.length > 0 && access(localPath.UTF8String, R_OK) == 0) {
            uint64_t copiedBytes = 0;
            if (copy_file_with_sha256(localPath.UTF8String, stagedPath.UTF8String, computedSha, &copiedBytes, &stageErr)) {
                staged = true;
                haveSha = true;
                log_line("[HTTP8766 %s] staged from localPath (%.2f MiB, sha256=%.16s)",
                         jobId.UTF8String, (double)copiedBytes / 1048576.0, computedSha);
            } else {
                log_line("[HTTP8766 %s] localPath copy failed (%s), checking URL fallbacks...",
                         jobId.UTF8String, stageErr.UTF8String ?: "?");
            }
        }

        // 2. Fallback to loopbackPackageURL (served by UniShelf's LocalOTAServer)
        if (!staged && loopbackURL.length > 0) {
            stageErr = nil;
            log_line("[HTTP8766 %s] downloading from loopbackPackageURL: %s",
                     jobId.UTF8String, loopbackURL.UTF8String);
            if (download_url_to_file(loopbackURL, stagedPath, computedSha, &haveSha, &stageErr)) {
                staged = true;
            }
        }

        // 3. Fallback to remote downloadURL (HTTP or HTTPS)
        if (!staged && downloadURL.length > 0 && ![downloadURL isEqualToString:loopbackURL]) {
            stageErr = nil;
            log_line("[HTTP8766 %s] downloading from downloadURL: %s",
                     jobId.UTF8String, downloadURL.UTF8String);
            if (download_url_to_file(downloadURL, stagedPath, computedSha, &haveSha, &stageErr)) {
                staged = true;
            }
        }

        if (!staged) {
            NSString *msg = stageErr.length > 0
                ? [NSString stringWithFormat:@"Failed to stage .ipa: %@", stageErr]
                : @"Failed to stage .ipa: localPath unreadable and no reachable download URL";
            log_line("[HTTP8766 %s] FAIL staging: %s", jobId.UTF8String, msg.UTF8String);
            finish_job(@"failed", msg, bundleID, appName, version);
            return;
        }

        // 4. Verify ZIP magic (PK\x03\x04)
        if (!check_zip_magic(stagedPath.UTF8String)) {
            NSString *msg = @"Invalid .ipa archive: missing ZIP header (PK\\x03\\x04)";
            log_line("[HTTP8766 %s] FAIL magic: %s", jobId.UTF8String, msg.UTF8String);
            finish_job(@"failed", msg, bundleID, appName, version);
            return;
        }

        // 5. Verify optional SHA-256
        if (expectedSha.length > 0) {
            if (!haveSha) {
                haveSha = compute_file_sha256(stagedPath.UTF8String, computedSha);
            }
            if (!haveSha || strcasecmp(computedSha, expectedSha.UTF8String) != 0) {
                NSString *msg = [NSString stringWithFormat:@"SHA-256 mismatch (got %.16s, expected %.16s)",
                                 haveSha ? computedSha : "error", expectedSha.UTF8String];
                log_line("[HTTP8766 %s] FAIL sha256: %s", jobId.UTF8String, msg.UTF8String);
                finish_job(@"failed", msg, bundleID, appName, version);
                return;
            }
        }

        // 6. Inspect Payload/*.app/Info.plist if bundleIdentifier / name / version missing or placeholder
        if (is_placeholder_bundle_id(bundleID) || appName.length == 0 || version.length == 0) {
            NSDictionary *infoPlist = extract_ipa_info_plist(stagedPath);
            if (infoPlist) {
                if (is_placeholder_bundle_id(bundleID)) {
                    id plistBid = infoPlist[@"CFBundleIdentifier"];
                    if ([plistBid isKindOfClass:[NSString class]] && [(NSString *)plistBid length] > 0) {
                        bundleID = (NSString *)plistBid;
                        log_line("[HTTP8766 %s] extracted CFBundleIdentifier=%s from Info.plist",
                                 jobId.UTF8String, bundleID.UTF8String);
                    }
                }
                if (appName.length == 0) {
                    id disp = infoPlist[@"CFBundleDisplayName"] ?: infoPlist[@"CFBundleName"];
                    if ([disp isKindOfClass:[NSString class]] && [(NSString *)disp length] > 0) {
                        appName = (NSString *)disp;
                    }
                }
                if (version.length == 0) {
                    id ver = infoPlist[@"CFBundleShortVersionString"] ?: infoPlist[@"CFBundleVersion"];
                    if ([ver isKindOfClass:[NSString class]] && [(NSString *)ver length] > 0) {
                        version = (NSString *)ver;
                    }
                }
            }
        }
        if (bundleID.length == 0) {
            bundleID = @"com.tb375fc.local.app";
        }
        NSString *displayLabel = appName.length > 0
            ? (version.length > 0 ? [NSString stringWithFormat:@"%@ v%@", appName, version] : appName)
            : bundleID;

        update_job(jobId, @"installing",
                   [NSString stringWithFormat:@"Installing %@ (%@)...", displayLabel, bundleID],
                   bundleID, appName, version);

        // 7. Install via InstallCoordination (Developer) -> LSApplicationWorkspace -> IX (Customer)
        double t0 = mono_now();
        NSError *instErr = nil;
        bool instOk = install_ipa_serialized(stagedPath, bundleID, &instErr);
        double elapsed = mono_now() - t0;

        if (instOk) {
            NSString *okMsg = [NSString stringWithFormat:@"Installed %@ (%@) in %.1fs",
                               displayLabel, bundleID, elapsed];
            log_line("[HTTP8766 %s] SUCCEEDED: %s", jobId.UTF8String, okMsg.UTF8String);
            finish_job(@"succeeded", okMsg, bundleID, appName, version);
        } else {
            NSString *errDesc = instErr
                ? [NSString stringWithFormat:@"%@ (%ld): %@",
                   instErr.domain ?: @"Error",
                   (long)instErr.code,
                   instErr.localizedDescription ?: @"Installation failed"]
                : @"InstallCoordination and LaunchServices installation failed";
            if (error_looks_like_codesign_issue(instErr)) {
                errDesc = [errDesc stringByAppendingString:
                    @" — Hint: Verify AppSync 24A446 is active and all Mach-O binaries inside the .ipa are 4K-pagesize signed."];
            }
            log_line("[HTTP8766 %s] FAILED: %s", jobId.UTF8String, errDesc.UTF8String);
            finish_job(@"failed", errDesc, bundleID, appName, version);
        }
    }
}

static void send_json_response(int clientFd, int statusCode, const char *statusText,
                               NSDictionary *payload, bool headOnly = false) {
    NSData *body = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
    if (!body) {
        body = [@"{\"ok\":false,\"error\":\"JSON serialization failed\"}" dataUsingEncoding:NSUTF8StringEncoding];
    }
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        "Content-Length: %lu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        statusCode, statusText, (unsigned long)body.length);
    if (hlen > 0 && hlen < (int)sizeof(hdr)) {
        if (send_all(clientFd, hdr, (size_t)hlen) && !headOnly && body.length > 0) {
            (void)send_all(clientFd, (const char *)body.bytes, body.length);
        }
    }
}

static void handle_http_client(int clientFd) {
    @autoreleasepool {
        struct timeval tv;
        tv.tv_sec = 15;
        tv.tv_usec = 0;
        setsockopt(clientFd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(clientFd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
        int nosig = 1;
        setsockopt(clientFd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif

        const size_t kMaxHeaderBytes = 64 * 1024;
        const size_t kMaxBodyBytes = 4 * 1024 * 1024;
        NSMutableData *raw = [NSMutableData dataWithCapacity:4096];
        uint8_t buf[4096];
        ssize_t hdrEnd = -1;

        while (raw.length < kMaxHeaderBytes && hdrEnd < 0) {
            ssize_t r = recv(clientFd, buf, sizeof(buf), 0);
            if (r > 0) {
                [raw appendBytes:buf length:(NSUInteger)r];
                const uint8_t *b = (const uint8_t *)raw.bytes;
                NSUInteger n = raw.length;
                for (NSUInteger i = 0; i + 3 < n; i++) {
                    if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n') {
                        hdrEnd = (ssize_t)(i + 4);
                        break;
                    }
                }
            } else if (r < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }

        if (hdrEnd < 0) {
            send_json_response(clientFd, 400, "Bad Request", @{@"ok": @NO, @"error": @"Malformed or incomplete HTTP headers"});
            close(clientFd);
            return;
        }

        NSString *hdrStr = [[NSString alloc] initWithBytes:raw.bytes length:(NSUInteger)hdrEnd encoding:NSUTF8StringEncoding];
        if (!hdrStr) {
            send_json_response(clientFd, 400, "Bad Request", @{@"ok": @NO, @"error": @"Invalid UTF-8 in HTTP headers"});
            close(clientFd);
            return;
        }

        NSArray<NSString *> *lines = [hdrStr componentsSeparatedByString:@"\r\n"];
        NSString *reqLine = lines.firstObject ?: @"";
        NSArray<NSString *> *reqParts = [reqLine componentsSeparatedByString:@" "];
        if (reqParts.count < 2) {
            send_json_response(clientFd, 400, "Bad Request", @{@"ok": @NO, @"error": @"Invalid HTTP request line"});
            close(clientFd);
            return;
        }

        NSString *method = reqParts[0].uppercaseString;
        NSString *rawTarget = reqParts[1];
        NSRange qRange = [rawTarget rangeOfString:@"?"];
        NSString *path = (qRange.location != NSNotFound) ? [rawTarget substringToIndex:qRange.location] : rawTarget;

        long long contentLength = 0;
        bool expectContinue = false;
        for (NSUInteger i = 1; i < lines.count; i++) {
            NSString *line = lines[i];
            if (line.length == 0) break;
            NSRange colon = [line rangeOfString:@":"];
            if (colon.location == NSNotFound) continue;
            NSString *key = [[line substringToIndex:colon.location] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]].lowercaseString;
            NSString *val = [[line substringFromIndex:colon.location + 1] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
            if ([key isEqualToString:@"content-length"]) {
                contentLength = atoll(val.UTF8String);
            } else if ([key isEqualToString:@"expect"] && [val.lowercaseString containsString:@"100-continue"]) {
                expectContinue = true;
            }
        }

        if (contentLength < 0 || (size_t)contentLength > kMaxBodyBytes) {
            send_json_response(clientFd, 413, "Payload Too Large", @{@"ok": @NO, @"error": @"Request body exceeds 4 MiB limit"});
            close(clientFd);
            return;
        }

        // Route GET/HEAD /health
        if ([path isEqualToString:@"/health"]) {
            if (![method isEqualToString:@"GET"] && ![method isEqualToString:@"HEAD"]) {
                send_json_response(clientFd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"Use GET /health"});
                close(clientFd);
                return;
            }
            BOOL busy = (gActiveJobCount.load() > 0 || gBootSyncInstalling.load()) ? YES : NO;
            send_json_response(clientFd, 200, "OK", @{
                @"ok": @YES,
                @"service": @"tb375fc-ipa-install",
                @"version": [NSString stringWithUTF8String:kDaemonVersion],
                @"port": @(kHttpDaemonPort),
                @"busy": @(busy),
            }, [method isEqualToString:@"HEAD"]);
            close(clientFd);
            return;
        }

        // Route GET /status/<jobId>
        if ([path hasPrefix:@"/status/"]) {
            if (![method isEqualToString:@"GET"] && ![method isEqualToString:@"HEAD"]) {
                send_json_response(clientFd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"Use GET /status/<jobId>"});
                close(clientFd);
                return;
            }
            NSString *jobId = [path substringFromIndex:@"/status/".length];
            NSDictionary *snapshot = nil;
            @synchronized(gJobs) {
                NSMutableDictionary *job = gJobs[jobId];
                if (job) snapshot = [job copy];
            }
            if (!snapshot) {
                send_json_response(clientFd, 404, "Not Found", @{@"ok": @NO, @"error": @"Unknown jobId"});
            } else {
                send_json_response(clientFd, 200, "OK", @{
                    @"ok": @YES,
                    @"jobId": snapshot[@"jobId"] ?: jobId,
                    @"status": snapshot[@"status"] ?: @"queued",
                    @"bundleIdentifier": snapshot[@"bundleIdentifier"] ?: @"",
                    @"name": snapshot[@"name"] ?: @"",
                    @"version": snapshot[@"version"] ?: @"",
                    @"message": snapshot[@"message"] ?: @"",
                }, [method isEqualToString:@"HEAD"]);
            }
            close(clientFd);
            return;
        }

        // Route POST /install
        if ([path isEqualToString:@"/install"]) {
            if (![method isEqualToString:@"POST"]) {
                send_json_response(clientFd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"Use POST /install"});
                close(clientFd);
                return;
            }

            if (expectContinue && (NSUInteger)hdrEnd == raw.length && contentLength > 0) {
                static const char kCont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                (void)send_all(clientFd, kCont, sizeof(kCont) - 1);
            }

            NSMutableData *body = [NSMutableData dataWithCapacity:(NSUInteger)contentLength];
            if (raw.length > (NSUInteger)hdrEnd) {
                NSUInteger avail = raw.length - (NSUInteger)hdrEnd;
                NSUInteger take = (contentLength > 0) ? MIN(avail, (NSUInteger)contentLength) : avail;
                [body appendBytes:((const uint8_t *)raw.bytes + hdrEnd) length:take];
            }
            while ((long long)body.length < contentLength) {
                size_t rem = (size_t)(contentLength - (long long)body.length);
                ssize_t r = recv(clientFd, buf, MIN(sizeof(buf), rem), 0);
                if (r > 0) {
                    [body appendBytes:buf length:(NSUInteger)r];
                } else if (r < 0 && errno == EINTR) {
                    continue;
                } else {
                    break;
                }
            }

            if ((long long)body.length < contentLength) {
                send_json_response(clientFd, 400, "Bad Request", @{@"ok": @NO, @"error": @"Incomplete request body"});
                close(clientFd);
                return;
            }

            NSError *jerr = nil;
            id parsed = [NSJSONSerialization JSONObjectWithData:body options:0 error:&jerr];
            if (![parsed isKindOfClass:[NSDictionary class]]) {
                send_json_response(clientFd, 400, "Bad Request", @{
                    @"ok": @NO,
                    @"error": [NSString stringWithFormat:@"Invalid JSON body: %@", jerr.localizedDescription ?: @"expected object"]
                });
                close(clientFd);
                return;
            }

            NSDictionary *reqDict = (NSDictionary *)parsed;
            NSString *localPath = json_string_field(reqDict, @"localPath");
            NSString *loopbackURL = json_string_field(reqDict, @"loopbackPackageURL");
            NSString *downloadURL = json_string_field(reqDict, @"downloadURL");
            if (localPath.length == 0 && loopbackURL.length == 0 && downloadURL.length == 0) {
                send_json_response(clientFd, 400, "Bad Request", @{
                    @"ok": @NO,
                    @"error": @"Missing localPath, loopbackPackageURL, or downloadURL"
                });
                close(clientFd);
                return;
            }

            NSString *jobId = nil;
            @synchronized(gJobs) {
                gNextJobSeq++;
                jobId = [NSString stringWithFormat:@"job-%llu", (unsigned long long)gNextJobSeq];
                NSMutableDictionary *job = [@{
                    @"jobId": jobId,
                    @"status": @"queued",
                    @"bundleIdentifier": json_string_field(reqDict, @"bundleIdentifier"),
                    @"name": json_string_field(reqDict, @"name"),
                    @"version": json_string_field(reqDict, @"version"),
                    @"message": @"Queued for installation",
                } mutableCopy];
                gJobs[jobId] = job;
                [gJobOrder addObject:jobId];
                // Keep memory bounded over long daemon uptime
                while (gJobOrder.count > 200) {
                    NSString *oldest = gJobOrder.firstObject;
                    NSString *st = gJobs[oldest][@"status"];
                    if ([st isEqualToString:@"succeeded"] || [st isEqualToString:@"failed"]) {
                        [gJobs removeObjectForKey:oldest];
                        [gJobOrder removeObjectAtIndex:0];
                    } else {
                        break;
                    }
                }
            }

            gActiveJobCount.fetch_add(1);
            NSDictionary *reqCopy = [reqDict copy];
            dispatch_async(gInstallQueue, ^{
                execute_install_job(jobId, reqCopy);
            });

            send_json_response(clientFd, 202, "Accepted", @{
                @"ok": @YES,
                @"jobId": jobId,
                @"status": @"queued",
                @"message": @"Queued for installation",
            });
            close(clientFd);
            return;
        }

        send_json_response(clientFd, 404, "Not Found", @{@"ok": @NO, @"error": @"Unknown endpoint"});
        close(clientFd);
    }
}

static int run_http_server_loop(int listenPort) {
    int srvFd = -1;
    for (int attempt = 1; attempt <= 5; attempt++) {
        srvFd = socket(AF_INET, SOCK_STREAM, 0);
        if (srvFd < 0) {
            log_line("HTTP8766 socket() failed errno=%d", errno);
            sleep(1);
            continue;
        }
        int reuse = 1;
        setsockopt(srvFd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)listenPort);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        if (bind(srvFd, (struct sockaddr *)&sa, sizeof(sa)) == 0 && listen(srvFd, 16) == 0) {
            break;
        }
        log_line("HTTP8766 bind/listen 127.0.0.1:%d failed (attempt %d/5, errno=%d)", listenPort, attempt, errno);
        close(srvFd);
        srvFd = -1;
        sleep(1);
    }

    if (srvFd < 0) {
        log_line("HTTP8766 FATAL: unable to bind 127.0.0.1:%d; exiting.", listenPort);
        return 1;
    }

    log_line("HTTP8766 READY: listening strictly on 127.0.0.1:%d (version=%s, pid=%d, uid=%d)",
             listenPort, kDaemonVersion, (int)getpid(), (int)getuid());

    dispatch_queue_t httpClientQueue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    for (;;) {
        struct sockaddr_in peer;
        socklen_t peerLen = sizeof(peer);
        int clientFd = accept(srvFd, (struct sockaddr *)&peer, &peerLen);
        if (clientFd < 0) {
            if (errno == EINTR) continue;
            log_line("HTTP8766 accept() error errno=%d", errno);
            usleep(100000);
            continue;
        }
        dispatch_async(httpClientQueue, ^{
            handle_http_client(clientFd);
        });
    }
    return 0;
}

// MARK: - Candidate Mac 8765 Host Discovery & Background Boot Sync

static NSMutableArray<NSString *> *build_candidate_hosts(int *outPort) {
    NSMutableArray<NSString *> *candHosts = [NSMutableArray array];
    int port = kDefaultPort;
    auto addHost = ^(NSString *h) {
        if (h.length > 0 && ![candHosts containsObject:h]) {
            [candHosts addObject:h];
        }
    };

    NSString *overrideStr = [NSString stringWithContentsOfFile:@"/private/var/ngpu/ipa-install-url.txt"
                                                      encoding:NSUTF8StringEncoding error:nil];
    if (overrideStr.length > 0) {
        NSString *trimmed = [overrideStr stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        NSArray<NSString *> *parts = [trimmed componentsSeparatedByString:@":"];
        if (parts.count >= 1 && parts[0].length > 0) {
            addHost(parts[0]);
        }
        if (parts.count >= 2 && parts[1].intValue > 0) {
            port = parts[1].intValue;
        }
    }
    addHost(@"172.19.111.162");
    addHost(@"172.20.10.3");
    addHost([NSString stringWithUTF8String:kDefaultHost]);
    if (outPort) *outPort = port;
    return candHosts;
}

static bool en0_has_ipv4(char *outBuf, size_t outSz) {
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) != 0 || !ifa) return false;
    bool found = false;
    for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_name || !p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        if (strcmp(p->ifa_name, "en0") != 0) continue;
        uint32_t ip = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
        uint8_t a = (ip >> 24) & 0xff, b = (ip >> 16) & 0xff, c = (ip >> 8) & 0xff, d = ip & 0xff;
        if (a == 0 || a == 127 || (a == 169 && b == 254)) continue;
        if (outBuf && outSz > 0) snprintf(outBuf, outSz, "%u.%u.%u.%u", a, b, c, d);
        found = true;
        break;
    }
    freeifaddrs(ifa);
    return found;
}

static void refresh_subnet_candidates(NSMutableArray<NSString *> *candHosts) {
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) != 0 || !ifa) return;
    for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_name || !p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        if (strcmp(p->ifa_name, "en0") != 0) continue;
        uint32_t ip = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
        uint8_t a = (ip >> 24) & 0xff, b = (ip >> 16) & 0xff, c = (ip >> 8) & 0xff, d = ip & 0xff;
        if (a == 0 || a == 127 || (a == 169 && b == 254)) continue;
        if (a == 172 && b == 20 && c == 10) {
            for (int last = 1; last <= 14; last++) {
                if (last == (int)d) continue;
                NSString *cand = [NSString stringWithFormat:@"172.20.10.%d", last];
                if (![candHosts containsObject:cand]) [candHosts addObject:cand];
            }
        } else {
            NSString *gw = [NSString stringWithFormat:@"%u.%u.%u.1", a, b, c];
            if (![candHosts containsObject:gw]) [candHosts addObject:gw];
        }
    }
    freeifaddrs(ifa);
}

static bool is_unishelf_manifest_entry(NSDictionary *app) {
    NSString *bid = [app[@"bundle_id"] isKindOfClass:[NSString class]] ? [app[@"bundle_id"] lowercaseString] : @"";
    NSString *name = [app[@"name"] isKindOfClass:[NSString class]] ? [app[@"name"] lowercaseString] : @"";
    if ([bid isEqualToString:@"dev.unishelf.hub"] ||
        [bid isEqualToString:@"com.unishelf.hub"] ||
        [bid containsString:@"unishelf"] ||
        [name containsString:@"unishelf"]) {
        return true;
    }
    return false;
}

static void write_unishelf_v20as_marker(void) {
    [@"v20as\n" writeToFile:[NSString stringWithUTF8String:kUniShelfV20asMarker]
                 atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

static void run_boot_wifi_sync(void) {
    @autoreleasepool {
        int syncLockFd = open(kSyncLockPath, O_CREAT | O_RDWR, 0666);
        if (syncLockFd >= 0 && flock(syncLockFd, LOCK_EX | LOCK_NB) != 0) {
            log_line("[BootSync] Another sync instance is already active; skipping.");
            close(syncLockFd);
            return;
        }

        int port = kDefaultPort;
        NSMutableArray<NSString *> *candHosts = build_candidate_hosts(&port);
        refresh_subnet_candidates(candHosts);

        log_line("[BootSync] Polling manifest across %lu candidate host(s) on port %d (primary=%s)...",
                 (unsigned long)candHosts.count, port, candHosts.firstObject.UTF8String ?: "?");

        int maxTries = 60;
        char hostBuf[128] = {};
        NSData *manifestData = nil;
        for (int attempt = 1; attempt <= maxTries && !manifestData; attempt++) {
            refresh_subnet_candidates(candHosts);
            for (NSString *cand in candHosts) {
                NSData *resp = http_get_small(cand.UTF8String, port, "/manifest.json", 800);
                if (resp && resp.length > 10) {
                    strlcpy(hostBuf, cand.UTF8String, sizeof(hostBuf));
                    strlcpy(gHost, hostBuf, sizeof(gHost));
                    gPort = port;
                    gHttpLogFailures.store(0);
                    gHttpLogReady.store(true, std::memory_order_release);
                    manifestData = resp;
                    log_line("[BootSync] CONNECTED to %s:%d! pid=%d uid=%d manifest=%lu B (attempt %d)",
                             hostBuf, port, (int)getpid(), (int)getuid(),
                             (unsigned long)manifestData.length, attempt);
                    break;
                }
            }
            if (!manifestData) {
                if (attempt == 1 || attempt % 5 == 0) {
                    log_line("[BootSync] Waiting for Wi-Fi / Mac server (port %d, %lu cands, attempt %d/%d)...",
                             port, (unsigned long)candHosts.count, attempt, maxTries);
                }
                sleep(3);
            }
        }

        if (!manifestData) {
            log_line("[BootSync] No Mac IPA server reachable on port %d after polling; finishing boot sync cleanly.", port);
            if (syncLockFd >= 0) close(syncLockFd);
            return;
        }

        // Log AMFI / MIDaemonConfiguration state NOW that HTTP logging is live!
        Class cfgCls = NSClassFromString(@"MIDaemonConfiguration");
        if (cfgCls && [cfgCls respondsToSelector:sel_registerName("sharedInstance")]) {
            id cfg = ((id (*)(id, SEL))objc_msgSend)(cfgCls, sel_registerName("sharedInstance"));
            if (cfg && [cfg respondsToSelector:sel_registerName("codeSigningEnforcementIsDisabled")]) {
                BOOL csDis = ((BOOL (*)(id, SEL))objc_msgSend)(cfg, sel_registerName("codeSigningEnforcementIsDisabled"));
                log_line("MIDaemonConfiguration.codeSigningEnforcementIsDisabled = %d", (int)csDis);
            }
        }

        NSError *jerr = nil;
        NSDictionary *manifest = [NSJSONSerialization JSONObjectWithData:manifestData options:0 error:&jerr];
        if (![manifest isKindOfClass:[NSDictionary class]]) {
            log_line("[BootSync] Invalid manifest JSON: %s", jerr.localizedDescription.UTF8String ?: "not a dict");
            gHttpLogReady.store(false, std::memory_order_release);
            if (syncLockFd >= 0) close(syncLockFd);
            return;
        }

        NSArray<NSDictionary *> *apps = manifest[@"apps"];
        if (![apps isKindOfClass:[NSArray class]] || apps.count == 0) {
            log_line("[BootSync] No apps in manifest; finishing boot sync.");
            gHttpLogReady.store(false, std::memory_order_release);
            if (syncLockFd >= 0) close(syncLockFd);
            return;
        }

        // Stage 1: Deploy Cryptex1,AppOS (Safari) + AppSync 24A446 + Bluetooth 24A446 onto persistent APFS!
        bool appOsOk = extract_tar_gz_from_http(hostBuf, port, "/cryptex-appos.tar.gz",
            "/private/var/mobile/CryptexApp", "/private/var/mobile/CryptexApp/.appos-ready", "CryptexAppOS");
        bool appSyncOk = extract_tar_gz_from_http(hostBuf, port, "/appsync-24a446.tar.gz",
            "/private/var/mobile/AppSync", "/private/var/mobile/AppSync/.appsync-ready", "AppSync24A446");
        bool btOk = extract_tar_gz_from_http(hostBuf, port, "/bluetooth-24a446.tar.gz",
            "/private/var/mobile/Bluetooth", "/private/var/mobile/Bluetooth/.bt-ready", "Bluetooth24A446");
        if (btOk && access("/private/var/mobile/AppSync/lib", F_OK) == 0 &&
            access("/private/var/mobile/Bluetooth/lib/QcaBTType0.dylib", F_OK) == 0) {
            NSString *srcLib = @"/private/var/mobile/Bluetooth/lib/QcaBTType0.dylib";
            NSString *dstLib = @"/private/var/mobile/AppSync/lib/QcaBTType0.dylib";
            NSFileManager *fm = [NSFileManager defaultManager];
            if (![fm fileExistsAtPath:dstLib]) {
                NSError *cpErr = nil;
                BOOL copied = [fm copyItemAtPath:srcLib toPath:dstLib error:&cpErr];
                chmod(dstLib.UTF8String, 0755);
                log_line("Bluetooth24A446: synced QcaBTType0.dylib -> AppSync/lib (ok=%d err=%s)",
                         (int)copied, cpErr ? cpErr.localizedDescription.UTF8String : "none");
            }
        }
        if (btOk && access("/usr/sbin/QcaBluetooth.runtime", F_OK) != 0) {
            log_line("BT_STAGED_REBOOT_READY: /private/var/mobile/Bluetooth/.bt-ready present (reboot once to activate M5-BT + bluetoothd!)");
        }

        if (access("/usr/lib/UniXNUAppSync.dylib", F_OK) != 0) {
            log_line("STAGE1_READY_REBOOT: appOsOk=%d appSyncOk=%d (AppSync not mounted yet; reboot once to activate AppSync + install IPAs!)",
                     (int)appOsOk, (int)appSyncOk);
            gHttpLogReady.store(false, std::memory_order_release);
            if (syncLockFd >= 0) close(syncLockFd);
            return;
        }
        log_line("AppSync 24A446 ACTIVE (/usr/lib/UniXNUAppSync.dylib present)! Proceeding to install %lu IPAs...", (unsigned long)apps.count);

        log_line("Manifest has %lu apps. Waiting 8s for SpringBoard/installcoordinationd readiness...", (unsigned long)apps.count);
        sleep(8);

        NSArray<NSDictionary *> *sorted = [apps sortedArrayUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
            uint64_t sa = [a[@"ipa_bytes"] unsignedLongLongValue];
            uint64_t sb = [b[@"ipa_bytes"] unsignedLongLongValue];
            if (sa < sb) return NSOrderedAscending;
            if (sa > sb) return NSOrderedDescending;
            return NSOrderedSame;
        }];

        int okCount = 0;
        int skipCount = 0;
        int failCount = 0;

        for (NSUInteger idx = 0; idx < sorted.count; idx++) {
            @autoreleasepool {
                NSDictionary *app = sorted[idx];
                NSString *bid = app[@"bundle_id"];
                NSString *name = app[@"name"] ?: bid;
                NSString *ver = app[@"version"] ?: @"?";
                NSString *ipaFile = app[@"ipa_file"];
                uint64_t ipaBytes = [app[@"ipa_bytes"] unsignedLongLongValue];
                NSString *ipaSha = app[@"ipa_sha256"] ?: @"";

                NSString *markerPath = [NSString stringWithFormat:@"%s/%@.sha256", kMarkerDir, bid];
                NSString *prevSha = [NSString stringWithContentsOfFile:markerPath encoding:NSUTF8StringEncoding error:nil];
                prevSha = [prevSha stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];

                if (prevSha.length > 0 && [prevSha isEqualToString:ipaSha] && is_app_installed_ls(bid)) {
                    log_line("[%lu/%lu] SKIP already installed: %s (%s v%s)",
                             (unsigned long)(idx + 1), (unsigned long)sorted.count,
                             name.UTF8String, bid.UTF8String, ver.UTF8String);
                    if (is_unishelf_manifest_entry(app)) write_unishelf_v20as_marker();
                    skipCount++;
                    continue;
                }

                log_line("[%lu/%lu] INSTALLING %s (%s v%s, %.1f MiB) ...",
                         (unsigned long)(idx + 1), (unsigned long)sorted.count,
                         name.UTF8String, bid.UTF8String, ver.UTF8String,
                         (double)ipaBytes / 1048576.0);

                NSString *urlPath = [NSString stringWithFormat:@"/%@", ipaFile];
                NSString *localPath = [NSString stringWithFormat:@"%s/%@", active_stage_dir(), ipaFile];
                ensure_dir(active_stage_dir(), 0777, 501, 501);

                bool dlOk = false;
                for (int tries = 1; tries <= 3 && !dlOk; tries++) {
                    if (tries > 1) {
                        log_line("  retrying download (%d/3) in 3s...", tries);
                        sleep(3);
                    }
                    dlOk = http_download_file(hostBuf, port, urlPath.UTF8String,
                                              localPath.UTF8String, ipaBytes, ipaSha.UTF8String);
                }
                if (!dlOk) {
                    log_line("[%lu/%lu] FAIL download: %s (%s)",
                             (unsigned long)(idx + 1), (unsigned long)sorted.count,
                             name.UTF8String, bid.UTF8String);
                    failCount++;
                    continue;
                }

                double tInst = mono_now();
                gBootSyncInstalling.store(true);
                NSError *err = nil;
                bool instOk = install_ipa_serialized(localPath, bid, &err);
                gBootSyncInstalling.store(false);

                unlink(localPath.UTF8String);

                if (instOk) {
                    [ipaSha writeToFile:markerPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
                    if (is_unishelf_manifest_entry(app)) write_unishelf_v20as_marker();
                    log_line("[%lu/%lu] INSTALLED OK: %s (%s v%s) in %.1fs (ls=%d)",
                             (unsigned long)(idx + 1), (unsigned long)sorted.count,
                             name.UTF8String, bid.UTF8String, ver.UTF8String,
                             mono_now() - tInst, (int)is_app_installed_ls(bid));
                    okCount++;
                } else {
                    log_line("[%lu/%lu] FAIL install: %s (%s)",
                             (unsigned long)(idx + 1), (unsigned long)sorted.count,
                             name.UTF8String, bid.UTF8String);
                    failCount++;
                }
            }
        }

        if (failCount == 0 && (okCount + skipCount) == (int)sorted.count) {
            [@"1\n" writeToFile:[NSString stringWithFormat:@"%s/ALL_DONE", kMarkerDir]
                     atomically:YES encoding:NSUTF8StringEncoding error:nil];
        }
        log_line("[BootSync] DONE: installed=%d skipped=%d failed=%d total=%lu",
                 okCount, skipCount, failCount, (unsigned long)sorted.count);
        gHttpLogReady.store(false, std::memory_order_release);
        if (syncLockFd >= 0) close(syncLockFd);
    }
}

static void run_unishelf_v20as_quick_check(void) {
    @autoreleasepool {
        if (access(kUniShelfV20asMarker, F_OK) == 0) return;
        if (access("/usr/lib/UniXNUAppSync.dylib", F_OK) != 0) return;

        int port = kDefaultPort;
        NSMutableArray<NSString *> *candHosts = build_candidate_hosts(&port);
        char ipBuf[64] = {};
        double wifiDeadline = mono_now() + 180.0;
        log_line("[UniShelfCheck] Marker unishelf-v20as missing; waiting for en0 IPv4 (up to 180s)...");
        while (mono_now() < wifiDeadline && !en0_has_ipv4(ipBuf, sizeof(ipBuf))) {
            sleep(3);
        }
        if (ipBuf[0] == '\0') {
            log_line("[UniShelfCheck] en0 did not get IPv4 within 180s; skipping update check.");
            return;
        }
        log_line("[UniShelfCheck] en0 ready (%s); probing Mac server on port %d (25s budget)...", ipBuf, port);
        double deadline = mono_now() + 25.0;
        char hostBuf[128] = {};
        NSData *manifestData = nil;

        while (mono_now() < deadline && !manifestData) {
            refresh_subnet_candidates(candHosts);
            for (NSString *cand in candHosts) {
                if (mono_now() >= deadline) break;
                NSData *resp = http_get_small(cand.UTF8String, port, "/manifest.json", 800);
                if (resp && resp.length > 10) {
                    strlcpy(hostBuf, cand.UTF8String, sizeof(hostBuf));
                    manifestData = resp;
                    break;
                }
            }
            if (!manifestData && mono_now() + 2.0 < deadline) {
                sleep(2);
            } else if (!manifestData) {
                break;
            }
        }

        if (!manifestData) {
            log_line("[UniShelfCheck] Mac server not reachable within 25s after en0 up; skipping update check.");
            return;
        }

        NSDictionary *manifest = [NSJSONSerialization JSONObjectWithData:manifestData options:0 error:nil];
        NSArray<NSDictionary *> *apps = [manifest isKindOfClass:[NSDictionary class]] ? manifest[@"apps"] : nil;
        if (![apps isKindOfClass:[NSArray class]]) return;

        for (NSDictionary *app in apps) {
            if (![app isKindOfClass:[NSDictionary class]] || !is_unishelf_manifest_entry(app)) continue;
            NSString *bid = app[@"bundle_id"];
            NSString *name = app[@"name"] ?: @"UniShelf";
            NSString *ver = app[@"version"] ?: @"?";
            NSString *ipaFile = app[@"ipa_file"];
            uint64_t ipaBytes = [app[@"ipa_bytes"] unsignedLongLongValue];
            NSString *ipaSha = app[@"ipa_sha256"] ?: @"";
            if (![bid isKindOfClass:[NSString class]] || bid.length == 0 ||
                ![ipaFile isKindOfClass:[NSString class]] || ipaFile.length == 0) {
                continue;
            }

            NSString *markerPath = [NSString stringWithFormat:@"%s/%@.sha256", kMarkerDir, bid];
            NSString *prevSha = [NSString stringWithContentsOfFile:markerPath encoding:NSUTF8StringEncoding error:nil];
            prevSha = [prevSha stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            if (prevSha.length > 0 && [prevSha isEqualToString:ipaSha] && is_app_installed_ls(bid)) {
                log_line("[UniShelfCheck] %s (%s v%s) already up to date; recording unishelf-v20as marker.",
                         name.UTF8String, bid.UTF8String, ver.UTF8String);
                write_unishelf_v20as_marker();
                return;
            }

            log_line("[UniShelfCheck] Updating %s (%s v%s) from %s:%d ...",
                     name.UTF8String, bid.UTF8String, ver.UTF8String, hostBuf, port);
            NSString *urlPath = [NSString stringWithFormat:@"/%@", ipaFile];
            NSString *localPath = [NSString stringWithFormat:@"%s/unishelf-update-%@.ipa", active_stage_dir(), bid];
            ensure_dir(active_stage_dir(), 0777, 501, 501);

            if (!http_download_file(hostBuf, port, urlPath.UTF8String,
                                    localPath.UTF8String, ipaBytes, ipaSha.UTF8String)) {
                log_line("[UniShelfCheck] Download failed for %s.", bid.UTF8String);
                return;
            }

            gBootSyncInstalling.store(true);
            NSError *instErr = nil;
            bool ok = install_ipa_serialized(localPath, bid, &instErr);
            gBootSyncInstalling.store(false);
            unlink(localPath.UTF8String);

            if (ok) {
                [ipaSha writeToFile:markerPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
                write_unishelf_v20as_marker();
                log_line("[UniShelfCheck] Updated %s (%s v%s) OK!", name.UTF8String, bid.UTF8String, ver.UTF8String);
            } else {
                log_line("[UniShelfCheck] Update install failed for %s: %s",
                         bid.UTF8String, instErr.localizedDescription.UTF8String ?: "unknown");
            }
            return;
        }
        log_line("[UniShelfCheck] Manifest reached on %s:%d but no UniShelf entry found.", hostBuf, port);
    }
}

// MARK: - Entry Point

int main(int argc, char **argv) {
    // When invoked by launchd as /System/Cryptexes/App/usr/libexec/webinspectord,
    // unconditionally double-fork the resident 127.0.0.1:8766 HTTP daemon child
    // (reparented to PID 1 with zero zombies) while the parent ALWAYS immediately
    // execv's the real Apple webinspectord so Cryptex1,AppOS stays 100% intact!
    if (argc > 0 && argv[0] && strstr(argv[0], "webinspectord") != NULL && access(kRealWebInspectord, X_OK) == 0) {
        pid_t child = fork();
        if (child == 0) {
            setsid();
            pid_t grand = fork();
            if (grand > 0) {
                _exit(0);
            }
            // Grandchild continues below as resident 127.0.0.1:8766 daemon!
        } else {
            if (child > 0) {
                int st = 0;
                (void)waitpid(child, &st, 0);
            }
            execv(kRealWebInspectord, argv);
            _exit(127);
        }
    }

    signal(SIGPIPE, SIG_IGN);

    @autoreleasepool {
        // Hold an os_transaction so launchd does not jetsam-kill the resident daemon
        typedef void *(*os_tx_fn)(const char *);
        os_tx_fn tx_create = (os_tx_fn)dlsym(RTLD_DEFAULT, "os_transaction_create");
        void *tx = tx_create ? tx_create("com.tb375fc.ipainstall.http8766") : NULL;
        (void)tx;

        const char *lockPath = kHttpLockPath;
        int listenPort = kHttpDaemonPort;
#ifdef TB375FC_HOST_TEST
        const char *envLock = getenv("TB375FC_TEST_LOCK");
        if (envLock && envLock[0]) lockPath = envLock;
        const char *envPort = getenv("TB375FC_TEST_PORT");
        if (envPort && atoi(envPort) > 0) listenPort = atoi(envPort);
#endif

#ifndef TB375FC_HOST_TEST
        gConsoleFd = open("/dev/console", O_WRONLY | O_NOCTTY);
        ensure_dir("/private/var/mobile/Library/Caches", 0755, (uid_t)-1, (gid_t)-1);
        ensure_dir(kMarkerDir, 0755, (uid_t)-1, (gid_t)-1);
        ensure_dir("/private/var/mobile/tmp", 0777, (uid_t)-1, (gid_t)-1);
        ensure_dir(kStageDir, 0777, (uid_t)-1, (gid_t)-1);
        gLogFd = open(kLogPath, O_CREAT | O_WRONLY | O_APPEND, 0644);
#else
        ensure_dir(active_stage_dir(), 0755, (uid_t)-1, (gid_t)-1);
#endif

        // Single-instance non-blocking flock for the resident 127.0.0.1:8766 daemon
        int httpLockFd = open(lockPath, O_CREAT | O_RDWR, 0666);
        if (httpLockFd >= 0 && flock(httpLockFd, LOCK_EX | LOCK_NB) != 0) {
            // Another resident daemon is already running; exit immediately!
            return 0;
        }

        log_line("START resident daemon (%s) pid=%d uid=%d euid=%d argv0=%s",
                 kDaemonVersion, (int)getpid(), (int)getuid(), (int)geteuid(), argc > 0 ? argv[0] : "?");

        // Initialize shared state for the HTTP server & install pipeline
        gInstallExecLock = [[NSLock alloc] init];
        gJobs = [NSMutableDictionary dictionary];
        gJobOrder = [NSMutableArray array];
        gInstallQueue = dispatch_queue_create("com.tb375fc.ipainstall.queue", DISPATCH_QUEUE_SERIAL);

#ifndef TB375FC_HOST_TEST
        // Dynamically load private installation frameworks once at startup
        const char *fws[] = {
            "/System/Library/Frameworks/CoreServices.framework/CoreServices",
            "/System/Library/PrivateFrameworks/InstalledContentLibrary.framework/InstalledContentLibrary",
            "/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation",
            "/System/Library/PrivateFrameworks/InstallCoordination.framework/InstallCoordination",
        };
        for (size_t i = 0; i < sizeof(fws) / sizeof(fws[0]); i++) {
            void *h = dlopen(fws[i], RTLD_NOW | RTLD_GLOBAL);
            log_line("dlopen(%s) -> %s", strrchr(fws[i], '/') + 1, h ? "OK" : (dlerror() ?: "FAIL"));
        }

        // Launch one-shot boot-time Mac 8765 sync on background thread ONLY when
        // ALL_DONE or .bt-ready (or QcaBTType0.dylib) is missing; otherwise run
        // the bounded 20s unishelf-v20as check if its marker is missing.
        char doneMarker[256];
        snprintf(doneMarker, sizeof(doneMarker), "%s/ALL_DONE", kMarkerDir);
        bool needBt = (access("/private/var/mobile/Bluetooth/.bt-ready", F_OK) != 0) ||
                      (access("/private/var/mobile/AppSync/lib", F_OK) == 0 &&
                       access("/private/var/mobile/AppSync/lib/QcaBTType0.dylib", F_OK) != 0);
        bool needBootSync = (access(doneMarker, F_OK) != 0) || needBt;

        if (needBootSync) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                run_boot_wifi_sync();
            });
        } else if (access(kUniShelfV20asMarker, F_OK) != 0) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                run_unishelf_v20as_quick_check();
            });
        }
#endif

        // Enter zero-idle-CPU blocking accept() loop on 127.0.0.1:8766
        return run_http_server_loop(listenPort);
    }
}
