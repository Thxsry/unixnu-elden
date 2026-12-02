// SPDX-License-Identifier: BSD-2-Clause-Patent
// Drop-in authenticated /sapd/provision and /sapd/status handlers for /usr/libexec/unixnu-appinstd.
// MUST be wired strictly AFTER the constant-time bearer token gate (!hasValidToken).
// Provisions persistent /private/var/elden-sapd/ (0 bytes added to boot ramdisk!) using strict
// filename allowlist, atomic temp-file + fsync + rename, and optional X-Expected-SHA256 verification.

#import <CommonCrypto/CommonDigest.h>
#import <spawn.h>
#import <sys/mount.h>
#import <sys/wait.h>

static pthread_mutex_t gSapdSpawnLock = PTHREAD_MUTEX_INITIALIZER;
static pid_t gSapdPid = -1;
static int gSapdLastSpawnRc = -1;
static int gSapdLastExitStatus = -1;
static int gSapdLastAccessRc = -2;
static int gSapdLastAccessErrno = 0;

static BOOL eldenEnsureDir(const char *path, mode_t mode) {
    struct stat st;
    if (lstat(path, &st) == 0) return S_ISDIR(st.st_mode);
    return mkdir(path, mode) == 0 || errno == EEXIST;
}

static BOOL eldenIsSapdListening(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NO;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_len = sizeof(sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons(8099);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    BOOL ok = (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
    close(fd);
    return ok;
}

// Launch /usr/libexec/elden-sapd/sapd-ios (bindfs-grafted onto /private/var/elden-sapd so
// Sandbox.kext global process-exec op 0x7d permits execution with 0 bytes in boot ramdisk).
static void eldenEnsureSapdRunning(const char *reason) {
    static const char *kStoreBin = "/private/var/elden-sapd/sapd-ios";
    static const char *kExecBin = "/usr/libexec/elden-sapd/sapd-ios";
    static const char *kLog = "/private/var/elden-sapd/sapd.log";
    struct stat st;
    if (lstat(kStoreBin, &st) != 0 || !S_ISREG(st.st_mode)) return;

    pthread_mutex_lock(&gSapdSpawnLock);
    (void)chmod(kStoreBin, 0755);
    errno = 0;
    gSapdLastAccessRc = access(kExecBin, X_OK);
    gSapdLastAccessErrno = (gSapdLastAccessRc == 0) ? 0 : errno;

    if (gSapdPid > 0) {
        int status = 0;
        pid_t w = waitpid(gSapdPid, &status, WNOHANG);
        if (w == 0) {
            pthread_mutex_unlock(&gSapdSpawnLock);
            return; // Still running.
        }
        gSapdLastExitStatus = status;
        consoleLog("APPINSTD-SAPD: previous sapd-ios pid=%d exited (w=%d status=0x%x)", (int)gSapdPid, (int)w, status);
        gSapdPid = -1;
    }
    if (eldenIsSapdListening()) {
        pthread_mutex_unlock(&gSapdSpawnLock);
        return;
    }

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    (void)posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    (void)posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, kLog, O_WRONLY | O_CREAT | O_APPEND, 0644);
    (void)posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, kLog, O_WRONLY | O_CREAT | O_APPEND, 0644);

    posix_spawnattr_t sa;
    posix_spawnattr_init(&sa);
    (void)posix_spawnattr_setflags(&sa, POSIX_SPAWN_CLOEXEC_DEFAULT);

    char *argv[] = { (char *)kExecBin, NULL };
    char *envp[] = {
        (char *)"ELDEN_SAPD_HOME=/private/var/elden-sapd/sapd-home",
        (char *)"HOME=/private/var/elden-sapd/sapd-home",
        (char *)"SAPD_ADDR=127.0.0.1:8099",
        (char *)"PATH=/usr/bin:/bin:/usr/sbin:/sbin",
        NULL
    };
    pid_t pid = -1;
    int rc = posix_spawn(&pid, kExecBin, &fa, &sa, argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&sa);
    gSapdLastSpawnRc = rc;
    if (rc == 0 && pid > 0) {
        gSapdPid = pid;
        consoleLog("APPINSTD-SAPD: spawned sapd-ios pid=%d (%s access=%d/%d)",
                   (int)pid, reason ?: "auto", gSapdLastAccessRc, gSapdLastAccessErrno);
    } else {
        consoleLog("APPINSTD-SAPD: posix_spawn failed rc=%d (%s) reason=%s access=%d/%d",
                   rc, strerror(rc), reason ?: "auto", gSapdLastAccessRc, gSapdLastAccessErrno);
    }
    pthread_mutex_unlock(&gSapdSpawnLock);
}

static NSString *eldenQueryLoopbackSapdHealth(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return nil;
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_len = sizeof(sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons(8099);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
        close(fd);
        return nil;
    }
    static const char req[] = "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    (void)send(fd, req, sizeof(req) - 1, 0);
    NSMutableData *buf = [NSMutableData dataWithCapacity:512];
    char tmp[1024];
    ssize_t n;
    while ((n = recv(fd, tmp, sizeof(tmp), 0)) > 0 && buf.length < 16384u) {
        [buf appendBytes:tmp length:(size_t)n];
    }
    close(fd);
    NSString *raw = [[NSString alloc] initWithData:buf encoding:NSUTF8StringEncoding];
    NSRange sep = [raw rangeOfString:@"\r\n\r\n"];
    return (sep.location != NSNotFound) ? [raw substringFromIndex:sep.location + 4] : nil;
}

static void handleSapdStatus(int fd) {
    static const char *kBase = "/private/var/elden-sapd";
    static const char *kAssets = "/private/var/elden-sapd/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2";
    NSMutableDictionary *files = [NSMutableDictionary dictionary];
    struct stat st;
    NSString *binPath = @"/private/var/elden-sapd/sapd-ios";
    files[@"sapd-ios"] = (lstat(binPath.UTF8String, &st) == 0 && S_ISREG(st.st_mode))
        ? @{@"exists": @YES, @"bytes": @(st.st_size), @"mode": @(st.st_mode & 0777)}
        : @{@"exists": @NO};
    for (NSString *name in @[@"CommerceKit", @"CommerceCore", @"CoreFP", @"CoreFP.icxs"]) {
        NSString *p = [NSString stringWithFormat:@"%s/%@", kAssets, name];
        files[name] = (lstat(p.UTF8String, &st) == 0 && S_ISREG(st.st_mode))
            ? @{@"exists": @YES, @"bytes": @(st.st_size)}
            : @{@"exists": @NO};
    }
    NSString *healthBody = eldenQueryLoopbackSapdHealth();
    if (healthBody.length == 0 && lstat("/private/var/elden-sapd/sapd-ios", &st) == 0 && S_ISREG(st.st_mode)) {
        eldenEnsureSapdRunning("status-kick");
        usleep(500000);
        healthBody = eldenQueryLoopbackSapdHealth();
    }
    struct statfs sfsVar, sfsBundle;
    uint32_t varFlags = (statfs("/private/var/elden-sapd", &sfsVar) == 0) ? sfsVar.f_flags : 0u;
    uint32_t bundleFlags = (statfs("/private/var/containers/Bundle/Application", &sfsBundle) == 0) ? sfsBundle.f_flags : 0u;
    int childExit = gSapdLastExitStatus;
    if (gSapdPid > 0) {
        int cst = 0;
        if (waitpid(gSapdPid, &cst, WNOHANG) > 0) {
            gSapdLastExitStatus = cst;
            childExit = cst;
            gSapdPid = -1;
        }
    }
    id healthObj = [NSNull null];
    if (healthBody.length > 0) {
        NSData *hd = [healthBody dataUsingEncoding:NSUTF8StringEncoding];
        id parsed = hd ? [NSJSONSerialization JSONObjectWithData:hd options:0 error:nil] : nil;
        if (parsed) healthObj = parsed;
    }
    NSString *logTail = @"";
    NSData *logData = [NSData dataWithContentsOfFile:@"/private/var/elden-sapd/sapd.log"];
    if (logData.length > 0) {
        NSUInteger keep = MIN(logData.length, (NSUInteger)4096);
        NSData *tail = [logData subdataWithRange:NSMakeRange(logData.length - keep, keep)];
        logTail = [[NSString alloc] initWithData:tail encoding:NSUTF8StringEncoding] ?: @"";
    }
    (void)kBase;
    struct stat graftSt;
    BOOL graftExists = (stat("/usr/libexec/elden-sapd/sapd-ios", &graftSt) == 0 && S_ISREG(graftSt.st_mode));
    sendJson(fd, 200, "OK", @{
        @"ok": @YES,
        @"listening": @(healthBody.length > 0),
        @"health": healthObj,
        @"files": files,
        @"log_tail": logTail,
        @"spawn_diag": @{
            @"exec_path": @"/usr/libexec/elden-sapd/sapd-ios",
            @"graft_exists": @(graftExists),
            @"pid": @((int)gSapdPid),
            @"spawn_rc": @(gSapdLastSpawnRc),
            @"exit_status": @(childExit),
            @"access_rc": @(gSapdLastAccessRc),
            @"access_errno": @(gSapdLastAccessErrno),
            @"var_mnt_flags": [NSString stringWithFormat:@"0x%x", varFlags],
            @"bundle_mnt_flags": [NSString stringWithFormat:@"0x%x", bundleFlags],
        },
    });
}

// POST /sapd/provision?name=<sapd-ios|CommerceKit|CommerceCore|CoreFP|CoreFP.icxs>
// Streams Content-Length body directly to temp file under /private/var/elden-sapd/,
// verifies optional X-Expected-SHA256, fsyncs, chmods, and atomically renames into place.
// launchd KeepAlive.PathState on /private/var/elden-sapd/sapd-ios auto-starts sapd immediately!
static void handleSapdProvision(int fd, const char *bodyPre, size_t bodyPreLen,
                                NSDictionary<NSString *, NSString *> *headers, NSString *query) {
    NSString *name = queryParam(query, @"name");
    NSString *dstPath = nil;
    mode_t dstMode = 0644;
    if ([name isEqualToString:@"sapd-ios"]) {
        dstPath = @"/private/var/elden-sapd/sapd-ios";
        dstMode = 0755;
    } else if ([name isEqualToString:@"CommerceKit"] ||
               [name isEqualToString:@"CommerceCore"] ||
               [name isEqualToString:@"CoreFP"] ||
               [name isEqualToString:@"CoreFP.icxs"]) {
        dstPath = [NSString stringWithFormat:
            @"/private/var/elden-sapd/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/%@", name];
        dstMode = 0644;
    } else {
        sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"invalid_name"});
        return;
    }

    NSString *clStr = headers[@"content-length"];
    long long contentLen = clStr.length ? strtoll(clStr.UTF8String, NULL, 10) : -1;
    if (contentLen <= 0 || contentLen > 64LL * 1024LL * 1024LL) {
        sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"invalid_content_length"});
        return;
    }

    const char *dirs[] = {
        "/private/var/elden-sapd",
        "/private/var/elden-sapd/sapd-home",
        "/private/var/elden-sapd/sapd-home/Library",
        "/private/var/elden-sapd/sapd-home/Library/Caches",
        "/private/var/elden-sapd/sapd-home/Library/Caches/ipatool",
        "/private/var/elden-sapd/sapd-home/Library/Caches/ipatool/sap",
        "/private/var/elden-sapd/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
        if (!eldenEnsureDir(dirs[i], 0755)) {
            sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": @"mkdir_failed", @"errno": @(errno)});
            return;
        }
    }

    NSString *tmpPath = [dstPath stringByAppendingFormat:@".tmp-%d", (int)getpid()];
    unlink(tmpPath.UTF8String);
    int ofd = open(tmpPath.UTF8String, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, dstMode);
    if (ofd < 0) {
        sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": @"open_failed", @"errno": @(errno)});
        return;
    }

    CC_SHA256_CTX sha;
    CC_SHA256_Init(&sha);
    long long written = 0;
    BOOL writeOk = YES;

    if (bodyPreLen > 0) {
        size_t take = (bodyPreLen > (size_t)contentLen) ? (size_t)contentLen : bodyPreLen;
        CC_SHA256_Update(&sha, bodyPre, (CC_LONG)take);
        if (write(ofd, bodyPre, take) != (ssize_t)take) writeOk = NO;
        else written += (long long)take;
    }
    char rbuf[32768];
    while (writeOk && written < contentLen) {
        size_t want = (size_t)MIN((long long)sizeof(rbuf), contentLen - written);
        ssize_t n = recv(fd, rbuf, want, 0);
        if (n <= 0) { writeOk = NO; break; }
        CC_SHA256_Update(&sha, rbuf, (CC_LONG)n);
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(ofd, rbuf + off, (size_t)(n - off));
            if (w <= 0) { writeOk = NO; break; }
            off += w;
        }
        written += n;
    }

    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &sha);
    char hex[65];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    hex[64] = '\0';
    NSString *gotSha = [NSString stringWithUTF8String:hex];

    NSString *expectSha = [headers[@"x-expected-sha256"] lowercaseString];
    if (!writeOk || written != contentLen) {
        close(ofd);
        unlink(tmpPath.UTF8String);
        sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"incomplete_upload", @"written": @(written)});
        return;
    }
    if (expectSha.length == 64 && ![expectSha isEqualToString:gotSha]) {
        close(ofd);
        unlink(tmpPath.UTF8String);
        sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"sha256_mismatch", @"got": gotSha, @"expected": expectSha});
        return;
    }
    (void)fchmod(ofd, dstMode);
    (void)fsync(ofd);
    close(ofd);
    if (rename(tmpPath.UTF8String, dstPath.UTF8String) != 0) {
        int en = errno;
        unlink(tmpPath.UTF8String);
        sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": @"rename_failed", @"errno": @(en)});
        return;
    }
    consoleLog("APPINSTD-SAPD: provisioned %s (%lld B sha256=%.16s)", dstPath.UTF8String, written, hex);
    if ([name isEqualToString:@"sapd-ios"]) {
        eldenEnsureSapdRunning("provision");
    }
    sendJson(fd, 200, "OK", @{
        @"ok": @YES,
        @"name": name,
        @"path": dstPath,
        @"bytes": @(written),
        @"sha256": gotSha,
    });
}
