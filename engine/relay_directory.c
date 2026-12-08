
#include "network_protocol.h"
#include <stdarg.h>

static char storage[256] = "torrents";
static int port = 3490;

// how long (seconds) a peer can go without sending updatetracker before we
// treat it as dead. read from the 3rd value in sconfig, 15 min if it's not there
static long long peer_timeout = 900;

static pthread_mutex_t file_lock =
    PTHREAD_MUTEX_INITIALIZER;

typedef struct
{
    int fd;
    int number;   // 1 for the first connection's thread, 2 for the next...
    char ip[64];  // address of the peer that connected, just for printing
} client_job;

// print one line with the time of day in front, so you can see when
// everything happened. the lock keeps lines from different threads apart
static pthread_mutex_t print_lock = PTHREAD_MUTEX_INITIALIZER;

static void clock_text(time_t when, char out[16])
{
    struct tm tm;
    localtime_r(&when, &tm);
    strftime(out, 16, "%H:%M:%S", &tm);
}

static void tlog(const char *fmt, ...)
{
    char now[16];
    va_list ap;

    va_start(ap, fmt);
    pthread_mutex_lock(&print_lock);
    clock_text(time(NULL), now);
    printf("[%s] ", now);
    vprintf(fmt, ap);
    pthread_mutex_unlock(&print_lock);
    va_end(ap);
}

// who sent the request this thread is handling ("Peer2", or the ip if we
// can't tell) and the thread's number. each thread has its own copy
static __thread char sender[80];
static __thread int thread_number;

// one line per request: time, who, what they asked -> what we answered
static void log_request(const char *fmt, ...)
{
    char text[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    tlog("%-6s %s  (thread %d)\n", sender, text, thread_number);
}

// every peer that has contacted us since the tracker started, for the
// "connected" messages and the "peers" command. only used for display
#define MAX_KNOWN 64
#define FIRST_PEER_PORT 5001 // our configs: PeerN listens on 5001 + N - 1

typedef struct
{
    char ip[64];
    int port; // port it serves files on, 0 until it shares something
    time_t first, last;
} known_peer;

static known_peer known[MAX_KNOWN];
static int known_count = 0;
static pthread_mutex_t known_lock = PTHREAD_MUTEX_INITIALIZER;

// "Peer2" for port 5002, "unnamed" if the port isn't one of ours
static void name_of(int peer_port, char out[16])
{
    int n = peer_port - FIRST_PEER_PORT + 1;

    if (n >= 1 && n <= 13)
        snprintf(out, 16, "Peer%d", n);
    else
        snprintf(out, 16, "unnamed");
}

// add a peer to the table. caller holds known_lock
static void add_known(const char *ip, int peer_port)
{
    if (known_count == MAX_KNOWN)
        return;

    known_peer *k = &known[known_count++];
    snprintf(k->ip, sizeof(k->ip), "%s", ip);
    k->port = peer_port;
    k->first = k->last = time(NULL);
}

// a createtracker/updatetracker names its peer, so use that as the sender
static void set_sender(const char *ip, int peer_port)
{
    char name[16];
    name_of(peer_port, name);

    if (!strcmp(name, "unnamed"))
        snprintf(sender, sizeof(sender), "%s:%d", ip, peer_port);
    else
        snprintf(sender, sizeof(sender), "%s", name);
}

// some request came in from this ip. REQ LIST and GET don't say which peer
// sent them, so we can only tell if there is one peer at that address
static void note_contact(const char *ip)
{
    known_peer *match = NULL;
    int matches = 0;

    pthread_mutex_lock(&known_lock);
    for (int i = 0; i < known_count; ++i)
    {
        if (!strcmp(known[i].ip, ip))
        {
            match = &known[i];
            matches++;
        }
    }

    snprintf(sender, sizeof(sender), "%s", ip);
    if (matches == 1)
    {
        match->last = time(NULL);
        if (match->port)
            set_sender(ip, match->port);
    }
    if (matches == 0)
        add_known(ip, 0);
    pthread_mutex_unlock(&known_lock);
}

// a createtracker/updatetracker worked, so now we know the peer's port too
static void note_peer(const char *ip, int peer_port)
{
    known_peer *match = NULL;
    int is_new = 0;

    pthread_mutex_lock(&known_lock);
    for (int i = 0; i < known_count; ++i)
    {
        if (strcmp(known[i].ip, ip))
            continue;
        if (known[i].port == peer_port)
        {
            match = &known[i];
            break;
        }
        if (known[i].port == 0)
            match = &known[i];
    }

    if (match)
    {
        is_new = match->port == 0;
        match->port = peer_port;
        match->last = time(NULL);
    }
    else
    {
        is_new = 1;
        add_known(ip, peer_port);
    }
    pthread_mutex_unlock(&known_lock);

    if (is_new)
    {
        char name[16];
        name_of(peer_port, name);
        tlog("%s>>> %s CONNECTED from %s:%d%s\n",
             color(GREEN), name, ip, peer_port, color(PLAIN));
    }
}

static void print_peers(void)
{
    pthread_mutex_lock(&known_lock);
    pthread_mutex_lock(&print_lock);

    printf("\n%-8s  %-21s  %-15s  %s\n",
           "Peer", "Address", "First connected", "Last request");

    for (int i = 0; i < known_count; ++i)
    {
        const known_peer *k = &known[i];
        char name[16] = "-", address[80], first[16], last[16];

        snprintf(address, sizeof(address), "%.63s", k->ip);
        if (k->port)
        {
            name_of(k->port, name);
            snprintf(address, sizeof(address), "%.63s:%d", k->ip, k->port);
        }
        clock_text(k->first, first);
        clock_text(k->last, last);

        printf("%-8s  %-21s  %-15s  %s (%lld s ago)\n",
               name, address, first, last,
               (long long)(time(NULL) - k->last));
    }

    if (!known_count)
        printf("no peers yet\n");
    printf("\n");

    pthread_mutex_unlock(&print_lock);
    pthread_mutex_unlock(&known_lock);
}

// reads commands typed in the tracker window
static void *keyboard_thread(void *unused)
{
    (void)unused;
    char line[64];

    while (fgets(line, sizeof(line), stdin))
    {
        char word[16] = "";
        sscanf(line, "%15s", word);

        if (!strcasecmp(word, "peers"))
            print_peers();
        else if (!strcasecmp(word, "clear"))
            clear_screen();
        else if (*word)
            tlog("unknown command; type \"peers\" or \"clear\"\n");
    }
    return NULL;
}

static void answer(int fd, const char *text)
{
    send_all(fd, text, strlen(text));
}

static void file_path(
    char out[512], const char *name)
{
    snprintf(out, 512, "%s/%s.track", storage, name);
}

static void create_record(int fd, const char *arg)
{
    char name[160], desc[160], hash[33], ip[64];
    long long size;
    int peer_port;

    if (sscanf(arg, "%159s %lld %159s %32s %63s %d",
               name, &size, desc, hash, ip,
               &peer_port) != 6 ||
        !good_name(name) ||
        size < 0 ||
        strlen(hash) != 32 ||
        peer_port < 1 || peer_port > 65535)
    {
        answer(fd, "<createtracker fail>\n");
        log_request("createtracker -> fail (bad or missing values)");
        return;
    }

    struct in_addr dummy;
    if (inet_pton(AF_INET, ip, &dummy) != 1)
    {
        answer(fd, "<createtracker fail>\n");
        log_request("createtracker %s -> fail (bad ip address)", name);
        return;
    }

    set_sender(ip, peer_port);

    char path[512];
    file_path(path, name);

    pthread_mutex_lock(&file_lock);

    int file = open(
        path, O_WRONLY | O_CREAT | O_EXCL, 0644);

    if (file < 0)
    {
        int already_exists = errno == EEXIST;
        pthread_mutex_unlock(&file_lock);

        answer(fd, already_exists ? "<createtracker ferr>\n" : "<createtracker fail>\n");
        log_request("createtracker %s -> %s", name,
                    already_exists ? "ferr (already exists)" : "fail");
        return;
    }

    FILE *f = fdopen(file, "w");

    if (!f)
    {
        close(file);
        unlink(path);
        pthread_mutex_unlock(&file_lock);
        answer(fd, "<createtracker fail>\n");
        log_request("createtracker %s -> fail", name);
        return;
    }

    fprintf(f,
            "Filename: %s\n"
            "Filesize: %lld\n"
            "Description: %s\n"
            "MD5: %s\n"
            "# peer IP:port:start:end:timestamp\n"
            "%s:%d:0:%lld:%lld\n",
            name, size, desc, hash,
            ip, peer_port, size,
            (long long)time(NULL));

    int ok = fclose(f) == 0;
    pthread_mutex_unlock(&file_lock);

    answer(fd, ok ? "<createtracker succ>\n" : "<createtracker fail>\n");

    if (ok)
        note_peer(ip, peer_port);

    log_request("createtracker %s (%lld bytes) -> %s",
                name, size, ok ? "succ" : "fail");
}

static void update_record(
    int fd, const char *arg)
{
    char name[160], ip[64], response[240];
    long long start, end;
    int peer_port;

    if (sscanf(arg, "%159s %lld %lld %63s %d",
               name, &start, &end, ip,
               &peer_port) != 5 ||
        !good_name(name) ||
        start < 0 || end < start ||
        peer_port < 1 || peer_port > 65535)
    {
        // spec wants <updatetracker filename fail>, so try to at least grab
        // the filename out of the message even if the rest of it is junk
        char first[160] = "";
        sscanf(arg, "%159s", first);
        snprintf(response, sizeof(response),
                 "<updatetracker %s fail>\n",
                 good_name(first) ? first : "unknown");
        answer(fd, response);
        log_request("updatetracker -> fail (bad or missing values)");
        return;
    }

    set_sender(ip, peer_port);

    char path[512];
    file_path(path, name);

    pthread_mutex_lock(&file_lock);

    size_t bytes = 0;
    char *raw = load_text(path, &bytes);

    if (!raw)
    {
        pthread_mutex_unlock(&file_lock);
        snprintf(response, sizeof(response),
                 "<updatetracker %s ferr>\n", name);
        answer(fd, response);
        log_request("updatetracker %s -> ferr (no such tracker file)", name);
        return;
    }

    FILE *f = fopen(path, "w");

    if (!f)
    {
        pthread_mutex_unlock(&file_lock);
        free(raw);
        snprintf(response, sizeof(response),
                 "<updatetracker %s fail>\n", name);
        answer(fd, response);
        log_request("updatetracker %s -> fail", name);
        return;
    }

    char *save = NULL;
    long long now = (long long)time(NULL);

    for (char *line = strtok_r(raw, "\n", &save);
         line;
         line = strtok_r(NULL, "\n", &save))
    {

        char old_ip[64];
        int old_port;
        long long old_start, old_end, old_time;

        // header lines (Filename:, MD5:, comments) don't match this pattern,
        // only the ip:port:start:end:timestamp peer lines do
        int fields = sscanf(line, "%63[^:]:%d:%lld:%lld:%lld",
                            old_ip, &old_port,
                            &old_start, &old_end, &old_time);

        // same peer as the one updating -> drop the old line, we write a
        // fresh one with the new byte range and timestamp below
        if (fields >= 2 &&
            !strcmp(ip, old_ip) &&
            peer_port == old_port)
            continue;

        // peer hasn't checked in within the timeout, so it's dead. leave it
        // out so nobody tries to download from it anymore
        if (fields == 5 && now - old_time > peer_timeout)
        {
            tlog("removing dead peer %s:%d from %s.track "
                   "(no update for %lld sec)\n",
                   old_ip, old_port, name, now - old_time);
            continue;
        }

        fprintf(f, "%s\n", line);
    }

    fprintf(f, "%s:%d:%lld:%lld:%lld\n",
            ip, peer_port,
            start, end, now);

    int ok = fclose(f) == 0;
    free(raw);

    pthread_mutex_unlock(&file_lock);

    snprintf(response, sizeof(response),
             "<updatetracker %s %s>\n",
             name, ok ? "succ" : "fail");

    answer(fd, response);

    struct in_addr dummy;
    if (ok && inet_pton(AF_INET, ip, &dummy) == 1)
        note_peer(ip, peer_port);

    log_request("updatetracker %s %lld %lld -> %s",
                name, start, end, ok ? "succ" : "fail");
}

static void list_records(int fd)
{
    typedef struct
    {
        char name[160], hash[33];
        long long size;
    } item;

    item records[128] = {0};
    int count = 0;

    pthread_mutex_lock(&file_lock);
    DIR *dir = opendir(storage);

    if (dir)
    {
        struct dirent *d;

        while ((d = readdir(dir)) &&
               count < 128)
        {
            size_t n = strlen(d->d_name);

            if (n < 7 ||
                strcmp(d->d_name + n - 6,
                       ".track"))
                continue;

            char path[512];

            snprintf(path, sizeof(path),
                     "%s/%s", storage,
                     d->d_name);

            FILE *f = fopen(path, "r");
            if (!f)
                continue;

            item x = {0};
            char line[LINE_MAX_LEN];

            while (fgets(line, sizeof(line), f))
            {
                if (!strncmp(line, "Filename: ", 10))
                    sscanf(line + 10, "%159s",
                           x.name);

                if (!strncmp(line, "Filesize: ", 10))
                    sscanf(line + 10, "%lld",
                           &x.size);

                if (!strncmp(line, "MD5: ", 5))
                    sscanf(line + 5, "%32s",
                           x.hash);
            }

            fclose(f);

            if (good_name(x.name) &&
                strlen(x.hash) == 32)
                records[count++] = x;
        }

        closedir(dir);
    }

    char line[512];

    snprintf(line, sizeof(line),
             "<REP LIST %d>\n", count);
    answer(fd, line);

    for (int i = 0; i < count; ++i)
    {
        snprintf(line, sizeof(line),
                 "<%d %.150s %lld %.32s>\n",
                 i + 1,
                 records[i].name,
                 records[i].size,
                 records[i].hash);

        answer(fd, line);
    }

    answer(fd, "<REP LIST END>\n");
    pthread_mutex_unlock(&file_lock);

    log_request("REQ LIST -> %d file%s", count, count == 1 ? "" : "s");
}

static void get_record(int fd, const char *arg)
{
    char name[160];

    if (sscanf(arg, "%159s", name) != 1)
    {
        answer(fd, "<REP GET ERROR>\n");
        log_request("GET -> error (use GET filename.track)");
        return;
    }

    size_t n = strlen(name);

    if (n <= 6 ||
        strcmp(name + n - 6, ".track"))
    {
        answer(fd, "<REP GET ERROR>\n");
        log_request("GET -> error (use GET filename.track)");
        return;
    }

    name[n - 6] = 0;

    if (!good_name(name))
    {
        answer(fd, "<REP GET ERROR>\n");
        log_request("GET -> error (use GET filename.track)");
        return;
    }

    char path[512];
    file_path(path, name);

    pthread_mutex_lock(&file_lock);

    size_t bytes = 0;
    char *data = load_text(path, &bytes);

    pthread_mutex_unlock(&file_lock);

    if (!data)
    {
        log_request("GET %s.track -> error (no such tracker file)", name);
        answer(fd, "<REP GET ERROR>\n");
        return;
    }

    char hash[33], tail[128];

    md5_data(data, bytes, hash);

    answer(fd, "<REP GET BEGIN>\n");
    send_all(fd, data, bytes);

    snprintf(tail, sizeof(tail),
             "<REP GET END %s>\n", hash);

    answer(fd, tail);

    log_request("GET %s.track -> sent", name);
    free(data);
}

static void *client_thread(void *arg)
{
    client_job *job = arg;
    int fd = job->fd;
    char from_ip[64];
    snprintf(from_ip, sizeof(from_ip), "%s", job->ip);
    thread_number = job->number;

    free(job);

    char line[LINE_MAX_LEN];

    if (read_line(fd, line, sizeof(line)) > 0)
    {
        note_contact(from_ip);

        size_t n = strlen(line);

        if (line[0] == '<' &&
            n >= 2 &&
            line[n - 1] == '>')
        {
            line[n - 1] = 0;

            memmove(line, line + 1,
                    strlen(line));
        }

        if (!strcmp(line, "REQ LIST"))
        {
            list_records(fd);
        }
        else if (!strncmp(line, "GET ", 4))
        {
            get_record(fd, line + 4);
        }
        else if (!strncmp(
                     line, "createtracker ", 14))
        {
            create_record(fd, line + 14);
        }
        else if (!strncmp(
                     line, "updatetracker ", 14))
        {
            update_record(fd, line + 14);
        }
        else
        {
            log_request("unknown command \"%.60s\"", line);
            answer(fd, "<ERR UNKNOWN COMMAND>\n");
        }
    }

    close(fd);
    return NULL;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    FILE *cfg = fopen("sconfig", "r");

    // sconfig is: <port> <tracker folder> [peer timeout in seconds]
    // the timeout is optional, if it's missing we keep the 900 sec default
    if (!cfg ||
        fscanf(cfg, "%d %255s %lld",
               &port, storage, &peer_timeout) < 2)
    {
        fprintf(stderr,
                "Missing/invalid sconfig "
                "(port and directory)\n");

        if (cfg)
            fclose(cfg);

        return 1;
    }

    fclose(cfg);

    if (peer_timeout <= 0)
        peer_timeout = 900;

    if (port < 1 || port > 65535 ||
        (mkdir(storage, 0755) &&
         errno != EEXIST))
    {
        perror("tracker configuration");
        return 1;
    }

    int listener = listen_on(port);

    if (listener < 0)
    {
        perror("tracker listen");
        return 1;
    }

    tlog("listening on port %d; "
           "directory %s/; dead peer timeout %lld sec\n",
           port, storage, peer_timeout);

    // only read the keyboard when we're in the foreground of a terminal
    // (the test scripts run the tracker in the background)
    pthread_t keyboard;
    if (isatty(STDIN_FILENO) &&
        tcgetpgrp(STDIN_FILENO) == getpgrp() &&
        pthread_create(&keyboard, NULL, keyboard_thread, NULL) == 0)
    {
        pthread_detach(keyboard);
        tlog("type \"peers\" to see who has connected, \"clear\" to clear the screen\n");
    }

    int connections = 0;

    while (1)
    {
        struct sockaddr_in peer_addr;
        socklen_t addr_len = sizeof(peer_addr);
        int fd = accept(listener,
                        (struct sockaddr *)&peer_addr, &addr_len);

        if (fd < 0)
        {
            if (errno == EINTR)
                continue;

            perror("accept");
            continue;
        }

        client_job *job = malloc(sizeof(*job));

        if (!job)
        {
            close(fd);
            continue;
        }

        job->fd = fd;

        // a client that connects but never sends must not hold a thread forever
        set_io_timeout(fd);

        // save the address of whoever connected so the thread can print it
        inet_ntop(AF_INET, &peer_addr.sin_addr, job->ip, sizeof(job->ip));
        job->number = ++connections;

        pthread_t thread;

        // every new connection gets its own worker thread, so one slow peer
        // can't hold up the others
        if (pthread_create(
                &thread, NULL,
                client_thread, job) != 0)
        {
            perror("pthread_create");
            close(fd);
            free(job);
            continue;
        }

        pthread_detach(thread);
    }

    close(listener);
    return 0;
}
