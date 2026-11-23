#include "network_protocol.h"
#include <ctype.h>
#include <signal.h>
#include <stdarg.h>

/*
 * Peer program.
 *
 * Running ./peer with no arguments starts ONE long-lived peer process:
 *   - a server thread that answers chunk requests from other peers,
 *   - a heartbeat thread that sends updatetracker for shared files every
 *     refresh period (clientThreadConfig.cfg),
 *   - a command prompt on stdin for manual testing (REQ LIST, GET x.track,
 *     createtracker ..., updatetracker ..., plus share/help/quit helpers).
 *     Each download runs in its own thread so the prompt stays usable.
 *
 * The old one-shot subcommands (./peer serve | share | list | get ...) are
 * kept so run_local_demo.sh keeps working.
 */

#define DEFAULT_REFRESH_SECONDS 900 /* spec: 15 minutes by default */

// Global peer configuration settings
static char tracker_ip[64];
static int tracker_port;
static int own_port;
static int refresh_seconds;
static char shared[256];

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

// Thread-safe work queue for parallel chunk downloads
typedef struct
{
    file_info *info;
    int output;
    size_t next_chunk, total_chunks;
    int failures;
    pthread_mutex_t queue_lock;
} chunk_queue;

// Arguments passed to each download worker thread
typedef struct
{
    chunk_queue *queue;
    int worker_no;
} worker_arg;

// Socket descriptor wrapper for incoming peer connections
typedef struct
{
    int fd;
} service_job;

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
    fprintf(stderr, "%s: ", peer_name);
    vfprintf(stderr, fmt, ap);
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
// Only async-signal-safe calls (write, _exit) are allowed here.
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

// Update the byte range available at this peer.
static int command_update(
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

    say("updatetracker %s %lld %lld %s %d\n",
        name, first, last, ip, own_port);

    if (tracker_request(req, &reply))
        return 1;

    say_reply(reply);

    int ok = strstr(reply, " succ>") != NULL;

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
        return command_update(name, 0, (long long)st.st_size);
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

// Download, verify and parse a tracker file.
static int get_tracker(
    const char *filename, file_info *info)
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

    // Parse file metadata headers and peer seed entries line by line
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

    // Try seeds with newer timestamps first.
    for (int i = 0; i < info->count; ++i)
    {
        for (int j = i + 1;
             j < info->count; ++j)
        {

            if (info->seeds[j].stamp >
                info->seeds[i].stamp)
            {

                seed tmp = info->seeds[i];
                info->seeds[i] = info->seeds[j];
                info->seeds[j] = tmp;
            }
        }
    }

    // Save a local copy of the verified .track file in cache/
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

    say("%s.track verified (MD5 ok); %d seed(s), %lld bytes\n",
        name, info->count, info->size);

    free(response);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Server side: answering other peers                                  */
/* ------------------------------------------------------------------ */

// Handle one incoming file-chunk request.
static void *handle_file_client(void *arg)
{
    service_job *job = arg;
    int fd = job->fd;

    free(job);

    char request[LINE_MAX_LEN];

    if (read_line(fd, request,
                  sizeof(request)) <= 0)
    {
        close(fd);
        return NULL;
    }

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

        send_all(fd, "<GET invalid>\n",
                 strlen("<GET invalid>\n"));

        close(fd);
        return NULL;
    }

    char path[512];

    snprintf(path, sizeof(path),
             "%s/%s", shared, name);

    int file = open(path, O_RDONLY);

    if (file < 0)
    {
        send_all(fd, "<GET missing>\n",
                 strlen("<GET missing>\n"));

        close(fd);
        return NULL;
    }

    // Read requested slice from disk without altering file offset
    unsigned char bytes[CHUNK_MAX];

    ssize_t n = pread(
        file, bytes, length, (off_t)offset);

    close(file);

    // Send data header followed by raw chunk bytes
    if (n != (ssize_t)length)
    {
        send_all(fd, "<GET missing>\n",
                 strlen("<GET missing>\n"));
    }
    else
    {
        char header[64];

        snprintf(header, sizeof(header),
                 "DATA %zu\n", length);

        if (!send_all(
                fd, header, strlen(header)))
        {

            send_all(fd, bytes, length);
        }
    }

    close(fd);
    return NULL;
}

// Periodically update the tracker with shared files.
static void *heartbeat(void *unused)
{
    (void)unused;

    while (1)
    {
        sleep((unsigned)refresh_seconds);

        DIR *d = opendir(shared);

        if (!d)
            continue;

        // Scan shared directory and refresh tracker status for each file
        struct dirent *entry;

        while ((entry = readdir(d)))
        {
            if (!good_name(entry->d_name))
                continue;

            // A file with a cached tracker is still downloading. Its size
            // on disk is pre-allocated, so it must not be advertised as
            // complete here (segment updates are sent by the downloader).
            char cache_path[256];
            snprintf(cache_path, sizeof(cache_path),
                     "cache/%s.track", entry->d_name);
            if (!access(cache_path, F_OK))
                continue;

            char path[512];

            snprintf(path, sizeof(path),
                     "%s/%s", shared,
                     entry->d_name);

            struct stat st;

            if (!stat(path, &st) &&
                S_ISREG(st.st_mode))
            {

                command_update(
                    entry->d_name,
                    0, (long long)st.st_size);
            }
        }

        closedir(d);
    }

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

        service_job *job =
            malloc(sizeof(*job));

        if (!job)
        {
            close(fd);
            continue;
        }

        job->fd = fd;

        pthread_t thread;

        if (pthread_create(
                &thread, NULL,
                handle_file_client, job))
        {

            close(fd);
            free(job);
            continue;
        }

        pthread_detach(thread);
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

// One-shot "serve" mode: file server + heartbeat in the foreground.
static int command_serve(void)
{
    static int listener;

    listener = listen_on(own_port);

    if (listener < 0)
    {
        say_err("cannot listen on port %d (%s)\n",
                own_port, strerror(errno));
        return 1;
    }

    start_heartbeat();

    say("serving folder %s/ on port %d\n", shared, own_port);

    serve_loop(&listener);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Client side: downloading                                            */
/* ------------------------------------------------------------------ */

// Download one chunk from a selected seed.
static int receive_chunk(
    const seed *s,
    const file_info *info,
    long long offset,
    size_t length,
    int output)
{
    int fd = connect_to(s->ip, s->port);

    if (fd < 0)
        return -1;

    // Request chunk and verify response header matches expected size
    char req[256], head[64];

    snprintf(req, sizeof(req),
             "<GET %s %lld %zu>\n",
             info->name, offset, length);

    if (send_all(fd, req, strlen(req)) ||
        read_line(fd, head, sizeof(head)) <= 0)
    {

        close(fd);
        return -1;
    }

    size_t announced;

    if (sscanf(head, "DATA %zu",
               &announced) != 1 ||
        announced != length)
    {

        close(fd);
        return -1;
    }

    // Receive the exact byte count into memory
    unsigned char buffer[CHUNK_MAX];
    size_t got = 0;

    while (got < length)
    {
        ssize_t n = recv(
            fd, buffer + got,
            length - got, 0);

        if (n < 0 && errno == EINTR)
            continue;

        if (n <= 0)
        {
            close(fd);
            return -1;
        }

        got += (size_t)n;
    }

    close(fd);

    // Write downloaded chunk directly to its target offset on disk
    size_t written = 0;

    while (written < length)
    {
        ssize_t n = pwrite(
            output,
            buffer + written,
            length - written,
            (off_t)(offset +
                    (long long)written));

        if (n < 0 && errno == EINTR)
            continue;

        if (n <= 0)
            return -1;

        written += (size_t)n;
    }

    return 0;
}

// Worker threads take the next available chunk.
static void *download_worker(void *arg)
{
    worker_arg *a = arg;
    chunk_queue *q = a->queue;

    int completed = 0, errors = 0;

    while (1)
    {
        // Atomically claim the next chunk index from the shared queue
        pthread_mutex_lock(&q->queue_lock);

        size_t chunk = q->next_chunk++;

        pthread_mutex_unlock(&q->queue_lock);

        if (chunk >= q->total_chunks)
            break;

        long long offset =
            (long long)chunk * CHUNK_MAX;

        size_t length =
            q->info->size - offset >= CHUNK_MAX ? CHUNK_MAX : (size_t)(q->info->size - offset);

        int success = 0;

        // Iterate through seeds until one serves the needed byte range
        for (int i = 0;
             i < q->info->count; ++i)
        {

            const seed *s =
                &q->info->seeds[i];

            if (s->first > offset ||
                s->last <
                    offset + (long long)length)
            {

                continue;
            }

            if (!receive_chunk(
                    s, q->info,
                    offset, length, q->output))
            {

                success = 1;
                break;
            }
        }

        if (success)
            completed++;
        else
            errors++;
    }

    // Record total chunk failures before exiting
    pthread_mutex_lock(&q->queue_lock);
    q->failures += errors;
    pthread_mutex_unlock(&q->queue_lock);

    say("worker %d finished: %d chunk(s), %d error(s)\n",
        a->worker_no, completed, errors);

    return NULL;
}

// Get the tracker file, then download the file using 4 workers.
static int command_get(const char *name)
{
    file_info info;

    if (get_tracker(name, &info))
        return 1;

    if (!info.count)
    {
        say_err("no seed is available for %s\n", info.name);
        return 1;
    }

    // Create and pre-allocate the destination file in the shared folder
    char path[512];

    snprintf(path, sizeof(path),
             "%s/%s", shared, info.name);

    int output = open(
        path, O_CREAT | O_TRUNC | O_RDWR, 0644);

    if (output < 0 ||
        ftruncate(output, (off_t)info.size))
    {
        say_err("cannot write %s (%s)\n", path, strerror(errno));

        if (output >= 0)
            close(output);

        return 1;
    }

    // Initialize shared chunk queue and spawn 4 worker threads
    chunk_queue q = {
        .info = &info,
        .output = output,
        .next_chunk = 0,
        .total_chunks = (size_t)((info.size + CHUNK_MAX - 1) /
                                 CHUNK_MAX),
        .failures = 0,
        .queue_lock = PTHREAD_MUTEX_INITIALIZER};

    pthread_t ids[4];
    worker_arg args[4];

    int started = 0;

    say("downloading %s (%lld bytes) with 4 threads, %d-byte chunks\n",
        info.name, info.size, CHUNK_MAX);

    for (int i = 0; i < 4; ++i)
    {
        args[i] = (worker_arg){
            .queue = &q,
            .worker_no = i};

        if (pthread_create(
                &ids[i], NULL,
                download_worker, &args[i]))
        {

            q.failures++;
            break;
        }

        started++;
    }

    // Wait for all worker threads to finish
    for (int i = 0; i < started; ++i)
        pthread_join(ids[i], NULL);

    pthread_mutex_destroy(&q.queue_lock);
    close(output);

    // Validate completed download against expected MD5 checksum
    char actual[33];

    if (q.failures ||
        md5_file(path, actual) ||
        strcmp(actual, info.hash))
    {
        say_err("download of %s FAILED (%d chunk error(s) or MD5 mismatch)\n",
                info.name, q.failures);

        return 1;
    }

    say("File %s download complete; MD5 match %s\n",
        info.name, actual);

    // Clean up cached tracker file and register as a new seed
    char cache_path[256];

    snprintf(cache_path, sizeof(cache_path),
             "cache/%s.track", info.name);

    unlink(cache_path);

    return command_update(
        info.name, 0, info.size);
}

// Thread wrapper so a download doesn't block the command prompt
static void *download_thread(void *arg)
{
    char *name = arg;
    command_get(name);
    free(name);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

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
           "  createtracker FILE SIZE DESC MD5 IP PORT   send as typed\n"
           "  updatetracker FILE START END IP PORT        send as typed\n"
           "  share FILE [description]       createtracker for a file in %s/\n"
           "  help | quit\n",
           shared);
    fflush(stdout);
    pthread_mutex_unlock(&out_lock);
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
    else if ((!strcasecmp(word, "REQ") && count >= 2 &&
              !strcasecmp(arg1, "LIST")) ||
             !strcasecmp(word, "list"))
    {
        command_list();
    }
    else if (!strcasecmp(word, "GET") && count >= 2)
    {
        // Download in the background so the prompt stays usable
        pthread_t t;
        char *name = strdup(arg1);
        if (!name || pthread_create(&t, NULL, download_thread, name))
        {
            say_err("could not start download thread\n");
            free(name);
        }
        else
        {
            pthread_detach(t);
        }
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

// ./peer with no arguments: server thread + heartbeat + command prompt
static int run_peer(void)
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

    start_heartbeat();

    struct sigaction sa = {0};
    sa.sa_handler = on_terminate;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    say("started; serving %s/ on port %d; tracker %s:%d; "
        "refresh every %d s\n",
        shared, own_port, tracker_ip, tracker_port, refresh_seconds);

    int interactive = isatty(STDIN_FILENO);
    if (interactive)
        print_help();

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

// Peer entry point.
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    init_name();

    if (config())
        return 1;

    if (argc == 1)
        return run_peer();

    // One-shot subcommands (used by run_local_demo.sh)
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
        return get_tracker(argv[2], &info);
    }

    if (argc == 3 &&
        !strcmp(argv[1], "get"))
    {

        return command_get(argv[2]);
    }

    if (argc == 5 &&
        !strcmp(argv[1], "update"))
    {

        return command_update(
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
