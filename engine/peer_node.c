#include "network_protocol.h"
#include <ctype.h>
#include <signal.h>
#include <stdarg.h>

/*
 * Peer program (CS4390 P2P project).
 *
 * Running ./peer with no arguments starts ONE long-lived peer process:
 *   - a server thread that answers chunk requests from other peers
 *     (one worker thread per connection, max 1024 bytes per request),
 *   - a heartbeat thread that, every refresh period, sends updatetracker
 *     for every shared file and re-checks unfinished downloads,
 *   - a command prompt on stdin (REQ LIST, GET x.track, UPDATE, createtracker,
 *     updatetracker, share, help, quit) for manual testing,
 *   - one thread per active download, which itself runs N worker threads.
 *
 * Download strategy (spec "Peer Program"):
 *   1. the file is split into fixed-size segments (transferConfig.cfg),
 *   2. segments are taken sequentially (lowest missing index first),
 *   3. for each segment the peer holding it with the NEWEST timestamp is
 *      used; peers that refuse connections are skipped,
 *   4. only after a whole segment is on disk is it recorded in the progress
 *      file (cache/<file>.progress) and announced with updatetracker.
 * A download survives crashes: on start-up the peer looks in cache/ for
 * unfinished files and fetches only the missing segments.
 *
 * The old one-shot subcommands (./peer serve | share | list | get ...) are
 * kept for run_quick_test.sh.
 */

#define DEFAULT_REFRESH_SECONDS 900 /* spec: 15 minutes by default */
#define DEFAULT_SEGMENT_SIZE 65536  /* bytes; a multiple of CHUNK_MAX */
#define DEFAULT_THREADS 4           /* worker threads per download */
#define DEFAULT_RETRY_SECONDS 10    /* wait before re-asking the tracker */
#define MAX_THREADS 16
#define MAX_DOWNLOADS 16
#define MAX_DEAD 64
#define MAX_MD5_RETRIES 3
#define UPLOAD_QUIET_SECONDS 10     /* see note_upload */

/* ------------------------------------------------------------------ */
/* Configuration and global state                                      */
/* ------------------------------------------------------------------ */

// clientThreadConfig.cfg / serverThreadConfig.cfg
static char tracker_ip[64];
static int tracker_port;
static int own_port;
static int refresh_seconds;
static char shared[256];

// transferConfig.cfg (optional; these defaults apply when it's missing)
static int segment_size = DEFAULT_SEGMENT_SIZE;
static int download_threads = DEFAULT_THREADS;
static int retry_seconds = DEFAULT_RETRY_SECONDS;
static int upload_delay_ms = 0; // pause before sending each chunk (demo pacing)

// Name printed in front of every log line, e.g. "Peer1". Taken from the
// PEER_NAME environment variable, or else from the folder the peer runs in.
static char peer_name[64] = "Peer";

// Prebuilt "<name> terminated\n" so the signal handler can print it safely
static char bye_line[96];

// IP this peer advertises to the tracker; looked up once, then reused
static char my_ip[64];
static pthread_mutex_t ip_lock = PTHREAD_MUTEX_INITIALIZER;

// Keeps lines from different threads from being mixed together on screen
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;

// 1 while this process runs a file server; partial files are only
// announced to the tracker when other peers can actually fetch them
static int serving = 0;

// Metadata for a single peer hosting a file range
typedef struct
{
    char ip[64];
    int port;
    long long first, last, stamp;
} seed;

// Parsed tracker metadata for a shared file
typedef struct
{
    char name[160], hash[33];
    long long size;
    seed seeds[MAX_SEEDS];
    int count;
} file_info;

// A peer that refused or dropped our connection. It is skipped until the
// tracker shows a newer timestamp for it (i.e. it came back and updated).
typedef struct
{
    char ip[64];
    int port;
    long long stamp;
} dead_peer;

// One file this peer is downloading. Shared by the download thread, its
// workers, the file server (to know which segments it may hand out) and
// the heartbeat. Every field is protected by dl_lock.
typedef struct
{
    int used;
    char name[160];
    char hash[33];
    long long size;
    int seg_size, nseg;   // nseg == 0 until the tracker file is read
    unsigned char *done;  // done[i] == 1 once segment i is on disk
    long long advertised; // bytes 0..advertised already told to tracker
    dead_peer dead[MAX_DEAD];
    int ndead;
} download_t;

static download_t downloads[MAX_DOWNLOADS];
static pthread_mutex_t dl_lock = PTHREAD_MUTEX_INITIALIZER;

// Serialises updatetracker calls for partial files, so a smaller range
// can never overwrite a larger one at the tracker
static pthread_mutex_t adv_lock = PTHREAD_MUTEX_INITIALIZER;

// Segment states inside one download round
enum
{
    SEG_TODO = 0,    // not on disk, nobody working on it
    SEG_TAKEN = 1,   // a worker is fetching it
    SEG_NOPEER = 2,  // no reachable peer has it (this round)
    SEG_DONE = 3     // on disk
};

// One pass over the missing segments using one tracker snapshot
typedef struct
{
    download_t *d;
    const file_info *info;
    int fd;              // output file in the shared folder
    char self_ip[64];    // to avoid downloading from ourselves
    unsigned char *state;
    int completed;       // segments finished this round
    pthread_mutex_t lock;
} round_t;

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */

// Print one event line to stdout as "PeerN: <message>"
static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&out_lock);
    printf("%s: ", peer_name);
    vprintf(fmt, ap);
    fflush(stdout);
    pthread_mutex_unlock(&out_lock);
    va_end(ap);
}

// Same as say(), but for errors, on stderr
static void say_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&out_lock);
    fprintf(stderr, "%s%s: ", color(RED), peer_name);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "%s", color(PLAIN));
    pthread_mutex_unlock(&out_lock);
    va_end(ap);
}

// Print a (possibly multi-line) tracker reply, one prefixed line at a time
static void say_reply(const char *reply)
{
    pthread_mutex_lock(&out_lock);
    const char *line = reply;
    while (*line)
    {
        const char *end = strchr(line, '\n');
        int len = end ? (int)(end - line) : (int)strlen(line);
        if (len > 0)
            printf("%s: %.*s\n", peer_name, len, line);
        if (!end)
            break;
        line = end + 1;
    }
    fflush(stdout);
    pthread_mutex_unlock(&out_lock);
}

// Work out the peer's display name: PEER_NAME, else the folder name
// with a capital first letter (peer1 -> Peer1)
static void init_name(void)
{
    const char *env = getenv("PEER_NAME");
    char cwd[512];

    if (env && *env)
    {
        snprintf(peer_name, sizeof(peer_name), "%s", env);
    }
    else if (getcwd(cwd, sizeof(cwd)))
    {
        const char *base = strrchr(cwd, '/');
        base = base ? base + 1 : cwd;
        if (*base)
            snprintf(peer_name, sizeof(peer_name), "%.63s", base);
    }

    peer_name[0] = (char)toupper((unsigned char)peer_name[0]);
    snprintf(bye_line, sizeof(bye_line), "%s terminated\n", peer_name);
}

// Ctrl-C or kill: print "PeerN terminated" and stop.
// Only async-signal-safe calls (write, _exit) are allowed here. Progress
// files are written atomically, so stopping at any moment is safe.
static void on_terminate(int sig)
{
    (void)sig;
    ssize_t ignored = write(STDOUT_FILENO, bye_line, strlen(bye_line));
    (void)ignored;
    _exit(0);
}

/* ------------------------------------------------------------------ */
/* Tracker communication                                               */
/* ------------------------------------------------------------------ */

// Find the IP this peer should advertise to the tracker.
// PEER_ADVERTISE_IP wins; otherwise use the local address of a connection
// to the tracker (the interface that actually reaches it).
static void local_ip(char out[64])
{
    pthread_mutex_lock(&ip_lock);

    if (!my_ip[0])
    {
        const char *lan_ip = getenv("PEER_ADVERTISE_IP");
        if (lan_ip && *lan_ip)
        {
            snprintf(my_ip, sizeof(my_ip), "%s", lan_ip);
        }
        else
        {
            int sock = connect_to(tracker_ip, tracker_port);
            if (sock >= 0)
            {
                // Query the local socket address assigned by the OS
                struct sockaddr_in local;
                socklen_t n = sizeof(local);
                if (getsockname(sock, (struct sockaddr *)&local, &n) == 0)
                    inet_ntop(AF_INET, &local.sin_addr, my_ip, sizeof(my_ip));
                close(sock);
            }
        }
    }

    // Tracker unreachable: fall back to loopback, but don't cache it so
    // the real address is picked up once the tracker is back
    snprintf(out, 64, "%s", my_ip[0] ? my_ip : "127.0.0.1");

    pthread_mutex_unlock(&ip_lock);
}

// Send a command to the tracker and collect its reply.
static int tracker_request(
    const char *request, char **reply)
{
    int fd = connect_to(tracker_ip, tracker_port);
    if (fd < 0)
    {
        say_err("cannot reach tracker %s:%d (%s)\n",
                tracker_ip, tracker_port, strerror(errno));
        return -1;
    }

    // Transmit full request and signal EOF on the write half
    if (send_all(fd, request, strlen(request)))
    {
        close(fd);
        return -1;
    }
    shutdown(fd, SHUT_WR);

    size_t used = 0, cap = 8192;
    char *data = malloc(cap);

    if (!data)
    {
        close(fd);
        return -1;
    }

    // Read response dynamically, doubling buffer size as needed
    while (1)
    {
        if (used + 2048 + 1 > cap)
        {
            if (cap >= TRACKER_MAX * 2)
            {
                free(data);
                close(fd);
                return -1;
            }

            cap *= 2;
            char *larger = realloc(data, cap);

            if (!larger)
            {
                free(data);
                close(fd);
                return -1;
            }
            data = larger;
        }
        ssize_t n = recv(
            fd, data + used, cap - used - 1, 0);

        if (n < 0 && errno == EINTR)
            continue;

        if (n < 0)
        {
            free(data);
            close(fd);
            return -1;
        }
        if (!n)
            break;
        used += (size_t)n;
    }

    data[used] = 0;
    close(fd);

    *reply = data;
    return 0;
}

// Tell the tracker this peer holds bytes first..last of a file.
// Logged as one line: request -> reply.
static int tracker_update(
    const char *name, long long first, long long last)
{
    if (!good_name(name) ||
        first < 0 || last < first)
    {
        say_err("usage: updatetracker FILE START END\n");
        return 1;
    }

    char ip[64], req[LINE_MAX_LEN];
    char *reply = NULL;

    local_ip(ip);

    snprintf(req, sizeof(req),
             "<updatetracker %s %lld %lld %s %d>\n",
             name, first, last, ip, own_port);

    if (tracker_request(req, &reply))
        return 1;

    // Strip the trailing newline so request and reply fit on one line
    char *nl = strchr(reply, '\n');
    if (nl)
        *nl = 0;

    int ok = strstr(reply, " succ>") != NULL;

    // Short form when it worked, the tracker's exact reply when it didn't
    say("updatetracker %s %lld %lld %s %d -> %s\n",
        name, first, last, ip, own_port, ok ? "succ" : reply);

    free(reply);
    return ok ? 0 : 1;
}

// Register one complete shared file with an optional description.
// Spaces in the description become '_' because protocol fields are
// space-separated. If another peer already created the tracker file,
// register this peer as a seed with updatetracker instead.
static int command_share(const char *name, const char *description)
{
    if (!good_name(name))
    {
        say_err("bad file name: %s\n", name ? name : "");
        return 1;
    }

    char path[512], hash[33], desc[160];
    char ip[64], req[LINE_MAX_LEN];

    // Clean up the description so it is a single protocol token
    snprintf(desc, sizeof(desc), "%s",
             description && *description ? description : "no_description");
    for (char *c = desc; *c; ++c)
        if (isspace((unsigned char)*c) || *c == '<' || *c == '>')
            *c = '_';

    snprintf(path, sizeof(path),
             "%s/%s", shared, name);

    // Verify file exists, is a regular file, and compute its MD5
    struct stat st;

    if (stat(path, &st) ||
        !S_ISREG(st.st_mode) ||
        md5_file(path, hash))
    {
        say_err("cannot share %s (not found in %s/)\n", name, shared);
        return 1;
    }

    local_ip(ip);

    // Format and send the tracker creation message
    snprintf(req, sizeof(req),
             "<createtracker %s %lld %s %s %s %d>\n",
             name, (long long)st.st_size, desc,
             hash, ip, own_port);

    say("createtracker %s %lld %s %s %s %d\n",
        name, (long long)st.st_size, desc, hash, ip, own_port);

    char *reply = NULL;

    if (tracker_request(req, &reply))
        return 1;

    say_reply(reply);

    int ok = strstr(reply, "createtracker succ") != NULL;
    int exists = strstr(reply, "createtracker ferr") != NULL;

    free(reply);

    if (exists)
    {
        say("tracker file already exists; registering as a seed\n");
        return tracker_update(name, 0, (long long)st.st_size);
    }

    return ok ? 0 : 1;
}

// Ask the tracker for the list of available files.
static int command_list(void)
{
    char *reply = NULL;

    say("REQ LIST\n");

    if (tracker_request("<REQ LIST>\n", &reply))
        return 1;

    say_reply(reply);

    free(reply);
    return 0;
}

// Send a createtracker/updatetracker line exactly as typed (manual testing)
static int command_raw(const char *line)
{
    char req[LINE_MAX_LEN], *reply = NULL;

    snprintf(req, sizeof(req), "<%s>\n", line);
    say("%s\n", line);

    if (tracker_request(req, &reply))
        return 1;

    say_reply(reply);
    free(reply);
    return 0;
}

// Download, verify (MD5) and parse a tracker file, and save it in cache/.
// quiet = 1 for the periodic re-checks done during a download.
static int get_tracker(
    const char *filename, file_info *info, int quiet)
{
    char name[160];

    if (strlen(filename) >= sizeof(name))
        return 1;

    snprintf(name, sizeof(name), "%s", filename);

    // Strip trailing ".track" extension if provided
    size_t n = strlen(name);

    if (n > 6 &&
        !strcmp(name + n - 6, ".track"))
        name[n - 6] = 0;

    if (!good_name(name))
    {
        say_err("bad file name: %s\n", filename);
        return 1;
    }

    char req[256];
    char *response = NULL;

    snprintf(req, sizeof(req),
             "<GET %s.track>\n", name);

    if (!quiet)
        say("GET %s.track\n", name);

    if (tracker_request(req, &response))
        return 1;

    // Locate payload boundaries in the tracker response
    char *begin = strstr(
        response, "<REP GET BEGIN>\n");

    char *end = strstr(
        response, "<REP GET END ");

    if (!begin || !end || end < begin)
    {
        say_err("tracker has no %s.track\n", name);

        free(response);
        return 1;
    }

    begin += strlen("<REP GET BEGIN>\n");

    size_t bytes = (size_t)(end - begin);

    // Verify integrity of the tracker payload via MD5
    char expected[33], actual[33];

    if (sscanf(end,
               "<REP GET END %32[0-9a-f]>",
               expected) != 1 ||
        md5_data(begin, bytes, actual) ||
        strcmp(expected, actual))
    {
        say_err("%s.track checksum failed\n", name);
        free(response);
        return 1;
    }

    memset(info, 0, sizeof(*info));

    char *contents = strndup(begin, bytes);

    if (!contents)
    {
        free(response);
        return 1;
    }

    // Parse file metadata headers and peer seed entries line by line.
    // Lines starting with # are comments and are ignored.
    char *save = NULL;

    for (char *line =
             strtok_r(contents, "\n", &save);
         line;
         line = strtok_r(NULL, "\n", &save))
    {

        if (!strncmp(line, "Filename: ", 10))
        {
            sscanf(line + 10, "%159s",
                   info->name);
        }
        else if (!strncmp(
                     line, "Filesize: ", 10))
        {

            sscanf(line + 10, "%lld",
                   &info->size);
        }
        else if (!strncmp(line, "MD5: ", 5))
        {

            sscanf(line + 5, "%32s",
                   info->hash);
        }
        else if (line[0] != '#' &&
                 strchr(line, ':') &&
                 info->count < MAX_SEEDS)
        {

            seed s = {0};

            if (sscanf(line,
                       "%63[^:]:%d:%lld:%lld:%lld",
                       s.ip, &s.port, &s.first,
                       &s.last, &s.stamp) == 5 &&
                s.port > 0 &&
                s.port <= 65535)
            {

                info->seeds[info->count++] = s;
            }
        }
    }

    free(contents);

    // Ensure required metadata fields are valid
    if (strcmp(info->name, name) ||
        strlen(info->hash) != 32 ||
        info->size < 0)
    {
        say_err("%s.track is malformed\n", name);
        free(response);
        return 1;
    }

    // Save a local copy of the verified .track file in cache/. Its
    // presence marks the download as unfinished until it completes.
    mkdir("cache", 0755);

    char cache_path[256];

    snprintf(cache_path, sizeof(cache_path),
             "cache/%s.track", name);

    FILE *f = fopen(cache_path, "wb");

    if (f)
    {
        fwrite(begin, 1, bytes, f);
        fclose(f);
    }

    if (!quiet)
        say("%s.track received, MD5 ok; %d peer%s sharing this file\n",
            name, info->count, info->count == 1 ? "" : "s");

    free(response);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Download bookkeeping (registry + progress file)                     */
/* ------------------------------------------------------------------ */

// Find an active download by file name. Caller holds dl_lock.
static download_t *dl_find(const char *name)
{
    for (int i = 0; i < MAX_DOWNLOADS; ++i)
        if (downloads[i].used && !strcmp(downloads[i].name, name))
            return &downloads[i];
    return NULL;
}

// Reserve a registry slot for a new download; NULL if it is already
// running or every slot is busy
static download_t *dl_claim(const char *name, int *already)
{
    download_t *slot = NULL;

    pthread_mutex_lock(&dl_lock);
    *already = dl_find(name) != NULL;
    for (int i = 0; !*already && i < MAX_DOWNLOADS; ++i)
    {
        if (!downloads[i].used)
        {
            slot = &downloads[i];
            memset(slot, 0, sizeof(*slot));
            slot->used = 1;
            snprintf(slot->name, sizeof(slot->name), "%s", name);
            break;
        }
    }
    pthread_mutex_unlock(&dl_lock);

    return slot;
}

// Free a registry slot when its download ends
static void dl_release(download_t *d)
{
    pthread_mutex_lock(&dl_lock);
    free(d->done);
    memset(d, 0, sizeof(*d));
    pthread_mutex_unlock(&dl_lock);
}

// Bytes 0..N that are on disk with no gap. Caller holds dl_lock.
static long long prefix_bytes(const download_t *d)
{
    int k = 0;
    while (k < d->nseg && d->done[k])
        k++;
    long long bytes = (long long)k * d->seg_size;
    return bytes > d->size ? d->size : bytes;
}

// Number of segments still missing. Caller holds dl_lock.
static int missing_segments(const download_t *d)
{
    int missing = 0;
    for (int i = 0; i < d->nseg; ++i)
        missing += !d->done[i];
    return missing;
}

static void progress_path(char out[256], const char *name)
{
    snprintf(out, 256, "cache/%s.progress", name);
}

// Write cache/<file>.progress ("the record file"): a header line with
// size, segment size and MD5, then one '0'/'1' per segment.
// Written to a temp file and renamed, so a crash never leaves half a file.
static void save_progress(download_t *d)
{
    char path[256], tmp[300];
    progress_path(path, d->name);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    pthread_mutex_lock(&dl_lock);
    size_t cap = (size_t)d->nseg + 128;
    char *buf = malloc(cap);
    if (!buf)
    {
        pthread_mutex_unlock(&dl_lock);
        return;
    }
    int len = snprintf(buf, cap, "%lld %d %s\n",
                       d->size, d->seg_size, d->hash);
    for (int i = 0; i < d->nseg; ++i)
        buf[len++] = d->done[i] ? '1' : '0';
    buf[len++] = '\n';
    pthread_mutex_unlock(&dl_lock);

    FILE *f = fopen(tmp, "w");
    if (f)
    {
        int ok = fwrite(buf, 1, (size_t)len, f) == (size_t)len;
        ok = (fclose(f) == 0) && ok;
        if (ok)
            rename(tmp, path);
        else
            unlink(tmp);
    }
    free(buf);
}

// Load a progress file left by an earlier run (crash or shutdown).
// It is ignored unless it describes the same file and segment size.
// Returns the number of segments already on disk.
static int load_progress(download_t *d)
{
    char path[256];
    progress_path(path, d->name);

    size_t bytes = 0;
    char *text = load_text(path, &bytes);
    if (!text)
        return 0;

    long long size = -1;
    int seg = 0, have = 0;
    char hash[33] = "";
    char *bits = strchr(text, '\n');

    pthread_mutex_lock(&dl_lock);
    if (bits &&
        sscanf(text, "%lld %d %32s", &size, &seg, hash) == 3 &&
        size == d->size && seg == d->seg_size && !strcmp(hash, d->hash))
    {
        bits++;
        for (int i = 0; i < d->nseg && bits[i] && bits[i] != '\n'; ++i)
        {
            d->done[i] = bits[i] == '1';
            have += d->done[i];
        }
    }
    pthread_mutex_unlock(&dl_lock);

    free(text);
    return have;
}

// Tell the tracker how much of a file we hold, if it grew since the last
// time (only after whole segments, per the spec). The complete file is
// announced by run_download instead, once its MD5 has been checked.
static void advertise_progress(download_t *d)
{
    if (!serving)
        return;

    pthread_mutex_lock(&adv_lock);

    char name[160];
    pthread_mutex_lock(&dl_lock);
    long long have = prefix_bytes(d);
    int changed = have > d->advertised && have < d->size;
    if (changed)
        d->advertised = have;
    snprintf(name, sizeof(name), "%s", d->name);
    pthread_mutex_unlock(&dl_lock);

    if (changed)
        tracker_update(name, 0, have);

    pthread_mutex_unlock(&adv_lock);
}

// Is a peer on our "gone" list (and not seen alive since)? Holds dl_lock.
static int is_dead(const download_t *d, const seed *s)
{
    for (int i = 0; i < d->ndead; ++i)
        if (d->dead[i].port == s->port &&
            !strcmp(d->dead[i].ip, s->ip) &&
            s->stamp <= d->dead[i].stamp)
            return 1;
    return 0;
}

// Remember that a peer refused our connection. Returns 1 if it was new.
static int mark_dead(download_t *d, const seed *s)
{
    int added = 0;

    pthread_mutex_lock(&dl_lock);
    if (!is_dead(d, s))
    {
        int slot = d->ndead < MAX_DEAD ? d->ndead++ : MAX_DEAD - 1;
        snprintf(d->dead[slot].ip, sizeof(d->dead[slot].ip), "%s", s->ip);
        d->dead[slot].port = s->port;
        d->dead[slot].stamp = s->stamp;
        added = 1;
    }
    pthread_mutex_unlock(&dl_lock);

    return added;
}

/* ------------------------------------------------------------------ */
/* Server side: answering other peers                                  */
/* ------------------------------------------------------------------ */

// May we hand out bytes offset..offset+length of this file? A file that
// is still downloading only serves the segments already on disk.
static int range_ready(const char *name, long long offset, size_t length)
{
    int ready = 1;

    pthread_mutex_lock(&dl_lock);
    download_t *d = dl_find(name);
    if (d)
    {
        if (!d->nseg)
        {
            ready = 0;
        }
        else
        {
            long long a = offset / d->seg_size;
            long long b = (offset + (long long)length - 1) / d->seg_size;
            for (long long i = a; i <= b && ready; ++i)
                if (i >= d->nseg || !d->done[i])
                    ready = 0;
        }
    }
    else
    {
        // Unfinished file from an earlier run that isn't resumed yet
        char cache_path[256];
        snprintf(cache_path, sizeof(cache_path), "cache/%s.track", name);
        if (!access(cache_path, F_OK))
            ready = 0;
    }
    pthread_mutex_unlock(&dl_lock);

    return ready;
}

// Print one line when another peer starts downloading a file from us. One
// download is many connections, so stay quiet while the same address keeps
// asking for the same file.
static void note_upload(const char *ip, const char *name)
{
    static struct
    {
        char ip[64], name[160];
        time_t last;
    } uploads[16];
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

    time_t now = time(NULL);
    int slot = 0, quiet = 0;

    pthread_mutex_lock(&lock);
    for (int i = 0; i < 16; ++i)
    {
        if (!strcmp(uploads[i].ip, ip) && !strcmp(uploads[i].name, name))
        {
            slot = i;
            quiet = now - uploads[i].last < UPLOAD_QUIET_SECONDS;
            break;
        }
        if (uploads[i].last < uploads[slot].last)
            slot = i; // otherwise reuse the oldest entry
    }
    snprintf(uploads[slot].ip, sizeof(uploads[slot].ip), "%s", ip);
    snprintf(uploads[slot].name, sizeof(uploads[slot].name), "%s", name);
    uploads[slot].last = now;
    pthread_mutex_unlock(&lock);

    if (!quiet)
        say("sending %s to %s\n", name, ip);
}

// Handle one connection from another peer. It may send several chunk
// requests in a row ("<GET file offset length>"); each one is answered
// with "DATA n" + n bytes, or <GET invalid> / <GET missing>.
static void *handle_file_client(void *arg)
{
    int fd = *(int *)arg;
    free(arg);

    char request[LINE_MAX_LEN];

    char client_ip[64] = "unknown";
    struct sockaddr_in client;
    socklen_t client_len = sizeof(client);
    if (!getpeername(fd, (struct sockaddr *)&client, &client_len))
        inet_ntop(AF_INET, &client.sin_addr, client_ip, sizeof(client_ip));

    while (read_line(fd, request, sizeof(request)) > 0)
    {
        // Parse and validate the requested filename, byte offset, and length
        char name[160];
        long long offset;
        size_t length;

        int ok = sscanf(
                     request, "<GET %159s %lld %zu>",
                     name, &offset, &length) == 3;

        if (!ok ||
            !good_name(name) ||
            offset < 0 ||
            length == 0 ||
            length > CHUNK_MAX)
        {
            // Spec: chunk requests over 1024 bytes must get <GET invalid>
            say("rejected chunk request \"%s\" (max %d bytes)\n",
                request, CHUNK_MAX);
            send_all(fd, "<GET invalid>\n", strlen("<GET invalid>\n"));
            break;
        }

        char path[512];
        snprintf(path, sizeof(path), "%s/%s", shared, name);

        int file = range_ready(name, offset, length)
                       ? open(path, O_RDONLY)
                       : -1;

        if (file < 0)
        {
            send_all(fd, "<GET missing>\n", strlen("<GET missing>\n"));
            break;
        }

        note_upload(client_ip, name);

        // Optional pacing (transferConfig.cfg upload_delay_ms), used by the
        // final demo so the large file takes long enough to download
        if (upload_delay_ms > 0)
            usleep((useconds_t)upload_delay_ms * 1000);

        // Build "DATA n\n" + the bytes in one buffer and send it with one
        // call. The slice is read with pread (no shared file offset).
        unsigned char reply[64 + CHUNK_MAX];
        int head = snprintf((char *)reply, 64, "DATA %zu\n", length);
        ssize_t n = pread(file, reply + head, length, (off_t)offset);
        close(file);

        if (n != (ssize_t)length)
        {
            send_all(fd, "<GET missing>\n", strlen("<GET missing>\n"));
            break;
        }

        if (send_all(fd, reply, (size_t)head + length))
            break;
    }

    close(fd);
    return NULL;
}

// Accept incoming peer connections forever; one detached thread each
static void *serve_loop(void *arg)
{
    int listener = *(int *)arg;

    while (1)
    {
        int fd = accept(listener, NULL, NULL);

        if (fd < 0)
        {
            if (errno == EINTR)
                continue;

            say_err("accept: %s\n", strerror(errno));
            continue;
        }

        // an idle or stuck downloader must not hold a thread forever
        set_io_timeout(fd);

        int *job = malloc(sizeof(*job));

        if (!job)
        {
            close(fd);
            continue;
        }

        *job = fd;

        pthread_t thread;

        if (pthread_create(&thread, NULL, handle_file_client, job))
        {
            close(fd);
            free(job);
            continue;
        }

        pthread_detach(thread);
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* Client side: downloading                                            */
/* ------------------------------------------------------------------ */

// Fetch bytes first..last of a file from one peer over one connection,
// in chunks of at most 1024 bytes, writing each at its offset on disk.
// Returns 0 on success, -1 if the peer can't be reached, -2 if it failed
// part-way (dropped connection, <GET missing>, timeout...).
static int fetch_segment(const seed *s, const char *name,
                         long long first, long long last, int output)
{
    int fd = connect_to(s->ip, s->port);
    if (fd < 0)
        return -1;

    unsigned char buffer[CHUNK_MAX];
    char req[256], head[64];

    for (long long off = first; off < last;)
    {
        size_t length = last - off >= CHUNK_MAX ? CHUNK_MAX
                                                : (size_t)(last - off);

        snprintf(req, sizeof(req), "<GET %s %lld %zu>\n", name, off, length);

        size_t announced = 0;
        if (send_all(fd, req, strlen(req)) ||
            read_line(fd, head, sizeof(head)) <= 0 ||
            sscanf(head, "DATA %zu", &announced) != 1 ||
            announced != length)
        {
            close(fd);
            return -2;
        }

        // Receive the exact byte count into memory
        size_t got = 0;
        while (got < length)
        {
            ssize_t n = recv(fd, buffer + got, length - got, 0);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
            {
                close(fd);
                return -2;
            }
            got += (size_t)n;
        }

        // Write the chunk directly to its offset in the output file
        size_t written = 0;
        while (written < length)
        {
            ssize_t n = pwrite(output, buffer + written, length - written,
                               (off_t)(off + (long long)written));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
            {
                close(fd);
                return -2;
            }
            written += (size_t)n;
        }

        off += (long long)length;
    }

    close(fd);
    return 0;
}

// Choose who to download bytes first..last from: a listed peer that holds
// the whole range, isn't us, isn't known to be gone, hasn't been tried for
// this segment yet; among those, the one with the newest timestamp.
static int pick_seed(round_t *r, long long first, long long last,
                     const unsigned char *tried)
{
    const file_info *info = r->info;
    int best = -1;

    pthread_mutex_lock(&dl_lock);
    for (int i = 0; i < info->count; ++i)
    {
        const seed *s = &info->seeds[i];

        if (tried[i] ||
            s->first > first || s->last < last ||
            (s->port == own_port && !strcmp(s->ip, r->self_ip)) ||
            is_dead(r->d, s))
            continue;

        if (best < 0 || s->stamp > info->seeds[best].stamp)
            best = i;
    }
    pthread_mutex_unlock(&dl_lock);

    return best;
}

// Worker thread: repeatedly take the lowest missing segment (sequential
// selection), download it from the best peer, fall back to the next best
// peer on failure, then record it and tell the tracker.
static void *segment_worker(void *arg)
{
    round_t *r = arg;
    download_t *d = r->d;
    const file_info *info = r->info;

    while (1)
    {
        // Claim the next segment nobody is working on
        int seg = -1;
        pthread_mutex_lock(&r->lock);
        for (int i = 0; i < d->nseg; ++i)
        {
            if (r->state[i] == SEG_TODO)
            {
                r->state[i] = SEG_TAKEN;
                seg = i;
                break;
            }
        }
        pthread_mutex_unlock(&r->lock);

        if (seg < 0)
            break;

        long long first = (long long)seg * d->seg_size;
        long long last = first + d->seg_size;
        if (last > d->size)
            last = d->size;

        unsigned char tried[MAX_SEEDS] = {0};
        int ok = 0;

        while (!ok)
        {
            int pick = pick_seed(r, first, last, tried);
            if (pick < 0)
                break;
            tried[pick] = 1;

            const seed *s = &info->seeds[pick];
            say("downloading %lld to %lld bytes of %s from %s %d (%d/%d)\n",
                first, last, d->name, s->ip, s->port, seg + 1, d->nseg);

            int rc = fetch_segment(s, d->name, first, last, r->fd);
            if (rc == 0)
            {
                ok = 1;
            }
            else if (mark_dead(d, s))
            {
                // Skip this peer until the tracker shows it updated again
                if (rc == -1)
                    say("cannot connect to %s %d (peer gone); "
                        "using other peers\n", s->ip, s->port);
                else
                    say("lost %s %d part-way through a segment; "
                        "using other peers\n", s->ip, s->port);
            }
        }

        if (ok)
        {
            pthread_mutex_lock(&dl_lock);
            d->done[seg] = 1;
            pthread_mutex_unlock(&dl_lock);

            pthread_mutex_lock(&r->lock);
            r->state[seg] = SEG_DONE;
            r->completed++;
            pthread_mutex_unlock(&r->lock);

            // Record first, then announce: never advertise unsaved data
            save_progress(d);
            advertise_progress(d);
        }
        else
        {
            pthread_mutex_lock(&r->lock);
            r->state[seg] = SEG_NOPEER;
            pthread_mutex_unlock(&r->lock);
        }
    }

    return NULL;
}

// Run worker threads over every missing segment once, using the peers in
// one tracker snapshot. Returns the number of segments completed.
static int run_round(download_t *d, const file_info *info, int fd)
{
    round_t r = {.d = d, .info = info, .fd = fd};
    pthread_mutex_init(&r.lock, NULL);
    local_ip(r.self_ip);

    r.state = calloc((size_t)d->nseg + 1, 1);
    if (!r.state)
        return 0;

    pthread_mutex_lock(&dl_lock);
    for (int i = 0; i < d->nseg; ++i)
        r.state[i] = d->done[i] ? SEG_DONE : SEG_TODO;
    pthread_mutex_unlock(&dl_lock);

    // Each thread fetches different (mutually exclusive) segments, usually
    // from different peers; they write straight into the same output file
    pthread_t ids[MAX_THREADS];
    int started = 0;
    for (int i = 0; i < download_threads; ++i)
    {
        if (pthread_create(&ids[i], NULL, segment_worker, &r))
            break;
        started++;
    }
    if (!started)
        segment_worker(&r); // could not start threads: do it ourselves

    for (int i = 0; i < started; ++i)
        pthread_join(ids[i], NULL);

    free(r.state);
    pthread_mutex_destroy(&r.lock);
    return r.completed;
}

// Download one file completely: get the tracker file, set up (or resume)
// the progress record, run rounds until every segment is on disk, then
// check the MD5, clean up cache/ and register as a full seed.
// Keeps re-asking the tracker while some segments have no live source.
static int run_download(const char *requested)
{
    char name[160];
    snprintf(name, sizeof(name), "%s", requested);
    size_t n = strlen(name);
    if (n > 6 && !strcmp(name + n - 6, ".track"))
        name[n - 6] = 0;

    if (!good_name(name))
    {
        say_err("bad file name: %s\n", requested);
        return 1;
    }

    char path[512], cache_track[256], progress[256];
    snprintf(path, sizeof(path), "%s/%s", shared, name);
    snprintf(cache_track, sizeof(cache_track), "cache/%s.track", name);
    progress_path(progress, name);

    // A file in shared/ without an unfinished marker is already complete
    if (access(cache_track, F_OK) && !access(path, F_OK))
    {
        say("already have %s; nothing to download\n", name);
        return 0;
    }

    int already = 0;
    download_t *d = dl_claim(name, &already);
    if (!d)
    {
        if (already)
            say("%s is already downloading\n", name);
        else
            say_err("too many downloads at once; try %s later\n", name);
        return already ? 0 : 1;
    }

    file_info *info = malloc(sizeof(*info));
    if (!info)
    {
        dl_release(d);
        return 1;
    }

    int fd = -1, rounds = 0, result = 1, last_missing = -1, md5_failures = 0;
    char actual[33] = "";

    while (1)
    {
        // Always work from the latest tracker file: other peers' ranges
        // grow as they download, and dead peers drop out
        if (get_tracker(name, info, rounds > 0))
        {
            // Nothing cached and the tracker doesn't know it: give up
            if (rounds == 0 && access(cache_track, F_OK))
                break;
            rounds++;
            sleep((unsigned)retry_seconds);
            continue;
        }

        if (fd < 0)
        {
            // First successful tracker read: size the record and the file
            int nseg = (int)((info->size + segment_size - 1) / segment_size);

            pthread_mutex_lock(&dl_lock);
            snprintf(d->hash, sizeof(d->hash), "%s", info->hash);
            d->size = info->size;
            d->seg_size = segment_size;
            d->done = calloc((size_t)nseg + 1, 1);
            d->nseg = d->done ? nseg : 0;
            pthread_mutex_unlock(&dl_lock);

            if (!d->done)
                break;

            // Open without truncating: an earlier run may have left data
            fd = open(path, O_CREAT | O_RDWR, 0644);
            struct stat st;
            if (fd < 0 || fstat(fd, &st) ||
                (st.st_size != info->size &&
                 ftruncate(fd, (off_t)info->size)))
            {
                say_err("cannot write %s (%s)\n", path, strerror(errno));
                break;
            }

            int have = load_progress(d);
            if (have)
                say("resuming %s: %d of %d segments already downloaded\n",
                    name, have, nseg);

            say("%s is %lld bytes: %d segment%s, %d threads\n",
                name, info->size, nseg, nseg == 1 ? "" : "s",
                download_threads);

            // Announce what we already have (after a resume)
            advertise_progress(d);
        }
        else if (info->size != d->size || strcmp(info->hash, d->hash))
        {
            say_err("tracker now describes a different %s; stopping\n", name);
            break;
        }

        int got = run_round(d, info, fd);
        rounds++;

        pthread_mutex_lock(&dl_lock);
        int missing = missing_segments(d);
        int nseg = d->nseg;
        pthread_mutex_unlock(&dl_lock);

        if (!missing)
        {
            // Every segment is here: the whole file must match its MD5
            if (!md5_file(path, actual) && !strcmp(actual, d->hash))
            {
                result = 0;
                break;
            }

            if (++md5_failures >= MAX_MD5_RETRIES)
            {
                say_err("%s failed its MD5 check %d times; giving up\n",
                        name, md5_failures);
                break;
            }

            say_err("%s failed its MD5 check; downloading it again\n", name);
            pthread_mutex_lock(&dl_lock);
            memset(d->done, 0, (size_t)d->nseg);
            d->advertised = 0;
            pthread_mutex_unlock(&dl_lock);
            save_progress(d);
            continue;
        }

        if (got == 0)
        {
            // No progress: nobody reachable has the next segments yet
            if (missing != last_missing)
                say("%s: %d of %d segments still missing and no live peer "
                    "has them; asking the tracker again every %d s\n",
                    name, missing, nseg, retry_seconds);
            last_missing = missing;
            sleep((unsigned)retry_seconds);
        }
        else
        {
            last_missing = -1;
            sleep(1); // let other peers report their new segments
        }
    }

    if (fd >= 0)
        close(fd);

    long long size = d->size;
    free(info);

    if (result == 0)
    {
        // Finished: drop the cached tracker file and the record
        unlink(cache_track);
        unlink(progress);
        dl_release(d);

        say("%sFile %s download complete (%lld bytes); MD5 match %s%s\n",
            color(GREEN), name, size, actual, color(PLAIN));

        // Now a full seed for this file
        pthread_mutex_lock(&adv_lock);
        tracker_update(name, 0, size);
        pthread_mutex_unlock(&adv_lock);
    }
    else
    {
        dl_release(d);
    }

    return result;
}

// Thread wrapper so a download doesn't block the command prompt
static void *download_thread(void *arg)
{
    char *name = arg;
    run_download(name);
    free(name);
    return NULL;
}

// Start a download in the background
static void start_download(const char *name)
{
    pthread_t t;
    char *copy = strdup(name);

    if (!copy || pthread_create(&t, NULL, download_thread, copy))
    {
        say_err("could not start download thread for %s\n", name);
        free(copy);
        return;
    }
    pthread_detach(t);
}

// Restart every unfinished download found in cache/ that isn't running
// (spec: on start-up and after each refresh period, only for files that
// are still incomplete)
static void resume_unfinished(const char *why)
{
    DIR *dir = opendir("cache");
    if (!dir)
        return;

    struct dirent *e;
    while ((e = readdir(dir)))
    {
        size_t n = strlen(e->d_name);
        if (n <= 6 || strcmp(e->d_name + n - 6, ".track"))
            continue;

        char name[160];
        snprintf(name, sizeof(name), "%.*s", (int)(n - 6), e->d_name);
        if (!good_name(name))
            continue;

        pthread_mutex_lock(&dl_lock);
        int active = dl_find(name) != NULL;
        pthread_mutex_unlock(&dl_lock);

        if (!active)
        {
            say("%s %s; fetching the missing parts\n", why, name);
            start_download(name);
        }
    }
    closedir(dir);
}

/* ------------------------------------------------------------------ */
/* Heartbeat                                                           */
/* ------------------------------------------------------------------ */

// Send updatetracker for the files we hold: complete ones, and the part we
// have so far of unfinished ones. only = one file name, or NULL for all.
// Returns the number of files announced.
static int announce_files(const char *only)
{
    int sent = 0;

    // Files still downloading. adv_lock is held from reading the size until
    // the tracker has it, so an older size never replaces a newer one.
    for (int i = 0; i < MAX_DOWNLOADS; ++i)
    {
        char name[160] = "";
        long long have = 0;

        pthread_mutex_lock(&adv_lock);
        pthread_mutex_lock(&dl_lock);
        if (downloads[i].used && downloads[i].nseg)
        {
            snprintf(name, sizeof(name), "%s", downloads[i].name);
            have = prefix_bytes(&downloads[i]);
        }
        pthread_mutex_unlock(&dl_lock);

        if (have > 0 && (!only || !strcmp(only, name)))
        {
            tracker_update(name, 0, have);
            sent++;
        }
        pthread_mutex_unlock(&adv_lock);
    }

    // Complete files in the shared folder
    DIR *d = opendir(shared);
    if (!d)
        return sent;

    struct dirent *entry;
    while ((entry = readdir(d)))
    {
        // hidden files such as .gitkeep are not shared
        if (entry->d_name[0] == '.' || !good_name(entry->d_name) ||
            (only && strcmp(only, entry->d_name)))
            continue;

        // A cached tracker file means it's still downloading; its size
        // on disk is pre-allocated, so it isn't announced as complete
        char path[600], cache_path[300];
        snprintf(cache_path, sizeof(cache_path),
                 "cache/%s.track", entry->d_name);
        if (!access(cache_path, F_OK))
            continue;

        snprintf(path, sizeof(path), "%s/%s", shared, entry->d_name);

        struct stat st;
        if (!stat(path, &st) && S_ISREG(st.st_mode))
        {
            tracker_update(entry->d_name, 0, (long long)st.st_size);
            sent++;
        }
    }

    closedir(d);
    return sent;
}

// Every refresh period: refresh our tracker entries so the tracker keeps us
// listed, and restart any unfinished download that stopped.
static void *heartbeat(void *unused)
{
    (void)unused;

    while (1)
    {
        sleep((unsigned)refresh_seconds);
        resume_unfinished("still incomplete:");
        announce_files(NULL);
    }

    return NULL;
}

// Start the background heartbeat thread
static void start_heartbeat(void)
{
    pthread_t ticker;

    if (!pthread_create(&ticker, NULL, heartbeat, NULL))
        pthread_detach(ticker);
    else
        say_err("could not start heartbeat thread\n");
}

// Open the listening socket and run the file server in a thread
static int start_server(void)
{
    static int listener;

    listener = listen_on(own_port);
    if (listener < 0)
    {
        say_err("cannot listen on port %d (%s)\n",
                own_port, strerror(errno));
        return 1;
    }

    pthread_t server;
    if (pthread_create(&server, NULL, serve_loop, &listener))
    {
        say_err("could not start server thread\n");
        return 1;
    }
    pthread_detach(server);

    serving = 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

// Optional transferConfig.cfg: "key value" lines, # for comments.
//   segment_size     bytes per segment (rounded down to a multiple of 1024)
//   threads          worker threads per download
//   retry_seconds    wait before re-asking the tracker when stuck
//   upload_delay_ms  pause before sending each 1024-byte chunk
static void read_transfer_config(void)
{
    FILE *f = fopen("transferConfig.cfg", "r");
    if (f)
    {
        char line[256], key[64];
        long value;

        while (fgets(line, sizeof(line), f))
        {
            if (line[0] == '#' || sscanf(line, "%63s %ld", key, &value) != 2)
                continue;

            if (!strcmp(key, "segment_size"))
                segment_size = (int)value;
            else if (!strcmp(key, "threads"))
                download_threads = (int)value;
            else if (!strcmp(key, "retry_seconds"))
                retry_seconds = (int)value;
            else if (!strcmp(key, "upload_delay_ms"))
                upload_delay_ms = (int)value;
        }
        fclose(f);
    }

    // Keep values sane
    if (segment_size < CHUNK_MAX)
        segment_size = CHUNK_MAX;
    segment_size -= segment_size % CHUNK_MAX;
    if (download_threads < 1)
        download_threads = 1;
    if (download_threads > MAX_THREADS)
        download_threads = MAX_THREADS;
    if (retry_seconds < 1)
        retry_seconds = 1;
    if (upload_delay_ms < 0)
        upload_delay_ms = 0;
}

// Read configuration files for this peer.
//   clientThreadConfig.cfg: tracker port, tracker IP, refresh seconds
//   serverThreadConfig.cfg: own listening port, shared folder
// Values may be on separate lines (as in the spec) or one line.
static int config(void)
{
    // Load tracker connection and heartbeat interval settings
    FILE *f =
        fopen("clientThreadConfig.cfg", "r");

    int fields = f ? fscanf(f, "%d %63s %d",
                            &tracker_port,
                            tracker_ip,
                            &refresh_seconds)
                   : 0;

    if (f)
        fclose(f);

    if (fields < 2)
    {
        fprintf(stderr,
                "Missing/invalid clientThreadConfig.cfg "
                "(tracker port, tracker IP, refresh seconds)\n");
        return 1;
    }

    // Refresh interval is optional; the spec default is 15 minutes
    if (fields == 2)
        refresh_seconds = DEFAULT_REFRESH_SECONDS;

    // Load local listening port and shared directory path
    f = fopen("serverThreadConfig.cfg", "r");

    if (!f ||
        fscanf(f, "%d %255s",
               &own_port, shared) != 2)
    {

        fprintf(stderr,
                "Missing/invalid serverThreadConfig.cfg "
                "(listen port, shared folder)\n");

        if (f)
            fclose(f);

        return 1;
    }

    fclose(f);

    // Validate parsed port numbers and refresh interval
    if (tracker_port < 1 ||
        tracker_port > 65535 ||
        own_port < 1 ||
        own_port > 65535 ||
        refresh_seconds < 1)
    {
        fprintf(stderr, "Invalid port or refresh value in config files\n");
        return 1;
    }

    read_transfer_config();

    // Ensure required working directories exist
    mkdir(shared, 0755);
    mkdir("cache", 0755);

    return 0;
}

/* ------------------------------------------------------------------ */
/* Interactive peer                                                    */
/* ------------------------------------------------------------------ */

static void print_help(void)
{
    pthread_mutex_lock(&out_lock);
    printf("Commands (angle brackets optional):\n"
           "  REQ LIST                       list tracker files\n"
           "  GET FILE.track                 get tracker file, then download FILE\n"
           "  UPDATE [FILE]                  tell the tracker what this peer has\n"
           "  createtracker FILE SIZE DESC MD5 IP PORT   send as typed\n"
           "  updatetracker FILE START END IP PORT        send as typed\n"
           "  share FILE [description]       createtracker for a file in %s/\n"
           "  help | clear | quit\n",
           shared);
    fflush(stdout);
    pthread_mutex_unlock(&out_lock);
}

// updatetracker typed without values: show the format, and one line that is
// correct for this peer (a complete file it really has)
static void update_usage(void)
{
    say("usage: updatetracker FILE START END IP PORT\n");

    DIR *dir = opendir(shared);
    if (!dir)
        return;

    struct dirent *e;
    while ((e = readdir(dir)))
    {
        if (e->d_name[0] == '.' || !good_name(e->d_name))
            continue;

        char path[600], cache_path[300], ip[64];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", shared, e->d_name);
        snprintf(cache_path, sizeof(cache_path), "cache/%s.track", e->d_name);

        // a cached tracker file means the download isn't finished
        if (stat(path, &st) || !S_ISREG(st.st_mode) ||
            !access(cache_path, F_OK))
            continue;

        local_ip(ip);
        say("example: updatetracker %s 0 %lld %s %d\n",
            e->d_name, (long long)st.st_size, ip, own_port);
        break;
    }
    closedir(dir);
}

// UPDATE [FILE]: send updatetracker with the byte range, IP and port filled
// in, for one file or for everything this peer has
static void command_update(const char *requested)
{
    char name[160];
    snprintf(name, sizeof(name), "%s", requested);

    // accept FILE.track too, like GET
    size_t n = strlen(name);
    if (n > 6 && !strcmp(name + n - 6, ".track"))
        name[n - 6] = 0;

    if (announce_files(*name ? name : NULL) == 0)
    {
        if (*name)
            say_err("nothing to update: this peer does not have %s\n", name);
        else
            say_err("nothing to update: this peer has no files yet\n");
    }
}

// Run one typed command. Returns 1 when the user asked to quit.
static int handle_command(char *line)
{
    // Trim whitespace and an optional surrounding <...>
    while (isspace((unsigned char)*line))
        line++;
    size_t n = strlen(line);
    while (n && isspace((unsigned char)line[n - 1]))
        line[--n] = 0;
    if (n >= 2 && line[0] == '<' && line[n - 1] == '>')
    {
        line[n - 1] = 0;
        line++;
        while (isspace((unsigned char)*line))
            line++;
    }
    if (!*line)
        return 0;

    char word[32] = "", arg1[160] = "", arg2[32] = "";
    int count = sscanf(line, "%31s %159s %31s", word, arg1, arg2);

    if (!strcasecmp(word, "quit") || !strcasecmp(word, "exit"))
        return 1;

    if (!strcasecmp(word, "help"))
    {
        print_help();
    }
    else if (!strcasecmp(word, "clear"))
    {
        pthread_mutex_lock(&out_lock);
        clear_screen();
        pthread_mutex_unlock(&out_lock);
    }
    else if (count == 1 && !strcmp(word, "updatetracker"))
    {
        update_usage();
    }
    else if (!strcasecmp(word, "UPDATE") && count <= 2)
    {
        command_update(arg1);
    }
    else if (!strcasecmp(word, "UPDATE"))
    {
        say("usage: UPDATE [FILE], or updatetracker FILE START END IP PORT\n");
    }
    else if (count == 1 && !strcmp(word, "createtracker"))
    {
        say("usage: createtracker FILE SIZE DESC MD5 IP PORT\n");
        say("or: share FILE (fills in the rest for a file in %s/)\n", shared);
    }
    else if (count == 1 && !strcasecmp(word, "GET"))
    {
        say("usage: GET FILE.track (REQ LIST shows the files)\n");
    }
    else if ((!strcasecmp(word, "REQ") && count >= 2 &&
              !strcasecmp(arg1, "LIST")) ||
             !strcasecmp(word, "list"))
    {
        command_list();
    }
    else if (!strcasecmp(word, "GET") && count >= 2)
    {
        // Download in the background so the prompt stays usable
        start_download(arg1);
    }
    else if (!strcmp(word, "createtracker") ||
             !strcmp(word, "updatetracker"))
    {
        command_raw(line);
    }
    else if (!strcasecmp(word, "share") && count >= 2)
    {
        // Everything after the file name is the description
        const char *desc = line + strlen(word);
        while (isspace((unsigned char)*desc))
            desc++;
        desc += strlen(arg1);
        while (isspace((unsigned char)*desc))
            desc++;
        command_share(arg1, desc);
    }
    else
    {
        say_err("unknown command \"%s\" (type help)\n", line);
    }

    return 0;
}

// ./peer with no arguments: server thread + heartbeat + downloads + prompt
static int run_peer(void)
{
    if (start_server())
        return 1;

    start_heartbeat();

    struct sigaction sa = {0};
    sa.sa_handler = on_terminate;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    say("started; sharing %s/ on port %d, tracker at %s:%d\n",
        shared, own_port, tracker_ip, tracker_port);

    // Crash recovery: pick up any download a previous run didn't finish
    resume_unfinished("found unfinished download");

    int interactive = isatty(STDIN_FILENO);
    if (interactive)
        say("type help to see all commands\n");

    char *line = NULL;
    size_t cap = 0;

    while (getline(&line, &cap, stdin) >= 0)
    {
        if (handle_command(line))
            break;
    }

    // stdin closed by a script (not a quit): keep sharing until killed
    if (!interactive && feof(stdin))
    {
        free(line);
        while (1)
            pause();
    }

    free(line);
    printf("%s", bye_line);
    return 0;
}

// One-shot "serve" mode: file server + heartbeat in the foreground.
static int command_serve(void)
{
    if (start_server())
        return 1;

    start_heartbeat();
    say("serving folder %s/ on port %d\n", shared, own_port);

    while (1)
        pause();
    return 0;
}

// Peer entry point.
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    init_name();

    if (config())
        return 1;

    if (argc == 1)
        return run_peer();

    // One-shot subcommands (used by run_quick_test.sh)
    if (argc == 2 &&
        !strcmp(argv[1], "serve"))
    {

        return command_serve();
    }

    if (argc == 2 &&
        !strcmp(argv[1], "list"))
    {

        return command_list();
    }

    if ((argc == 3 || argc == 4) &&
        !strcmp(argv[1], "share"))
    {

        return command_share(argv[2], argc == 4 ? argv[3] : NULL);
    }

    if (argc == 3 &&
        !strcmp(argv[1], "info"))
    {

        file_info info;
        return get_tracker(argv[2], &info, 0);
    }

    if (argc == 3 &&
        !strcmp(argv[1], "get"))
    {

        return run_download(argv[2]);
    }

    if (argc == 5 &&
        !strcmp(argv[1], "update"))
    {

        return tracker_update(
            argv[2],
            atoll(argv[3]),
            atoll(argv[4]));
    }

    fprintf(stderr,
            "Usage: ./peer                 (interactive peer)\n"
            "       ./peer serve | list | share FILE [DESC] | "
            "info FILE.track | get FILE | update FILE START END\n");

    return 1;
}
