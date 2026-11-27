#include "lkl_console_server.h"
#include "../../ps5/storage/sha256.h"
#include "lkl_core_abi.h"
#include "lkl_kobs.h"
#ifdef PLATFORM_PS5
#include "../../ps5/probes/ps5log.h"
#endif

#include <sys/types.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <time.h>

#define HTTP_CAPACITY 8192U
#define FRAME_CAPACITY 65536U
#define TOKEN_CAPACITY 129U
#define BOOT_ID_CAPACITY 65U
#define VIEWER_LIMIT 16U
#define DEFAULT_RING_KIB 1024U
#define DEFAULT_MAX_VIEWERS 4U
#define DEFAULT_QUEUE_KIB 256U
#define DEFAULT_SLOW_SECONDS 30U
#define DEFAULT_COLS 120U
#define DEFAULT_ROWS 40U
#define SHUTDOWN_WAIT_MS 2000U

extern const unsigned char lkl_xterm_js_start[], lkl_xterm_js_end[];
extern const unsigned char lkl_xterm_fit_js_start[], lkl_xterm_fit_js_end[];
extern const unsigned char lkl_xterm_css_start[], lkl_xterm_css_end[];
static void
console_startup_phase(const char *phase, int status)
{
#ifdef PLATFORM_PS5
    int native_error = errno;
    ps5log("console startup phase=%s status=%d errno=%d", phase, status,
        status == 0 ? 0 : native_error);
    ps5log_flush_wait(100);
#else
    (void)phase;
    (void)status;
#endif
}
static int
console_thread_create(pthread_t *thread, void *(*entry)(void *), void *opaque)
{
    pthread_attr_t attributes;
    int result = pthread_attr_init(&attributes);
    if (result != 0)
        return result;
    result = pthread_attr_setstacksize(&attributes, 1024U * 1024U);
    if (result == 0)
        result = pthread_create(thread, &attributes, entry, opaque);
    (void)pthread_attr_destroy(&attributes);
    return result;
}

static bool
thread_finished(atomic_bool *finished)
{
    for (unsigned elapsed = 0; elapsed < SHUTDOWN_WAIT_MS; elapsed++) {
        if (atomic_load_explicit(finished, memory_order_acquire))
            return true;
        usleep(1000);
    }
    return atomic_load_explicit(finished, memory_order_acquire);
}



struct lkl_console_server;

struct console_source {
    struct lkl_console_server *server;
    bool kernel;
    bool started;
    atomic_bool finished;
    pthread_t thread;
};

struct console_viewer {
    struct lkl_console_server *server;
    int descriptor;
    bool active;
    bool gap_pending;
    uint64_t gap_bytes;
    uint64_t offset;
    uint64_t last_progress_ms;
    uint64_t last_ping_ms;
    uint64_t last_pong_ms;
    pthread_t thread;
};

struct lkl_console_server {
    int listeners[2];
    size_t listener_count;
    int ctl_number;
    pthread_t thread;
    bool thread_started;
    atomic_bool thread_finished;
    struct console_source sources[2];
    atomic_bool stopping;
    atomic_bool sources_drained;
    char token[TOKEN_CAPACITY];
    char boot_id[BOOT_ID_CAPACITY];
    char bind_address[INET_ADDRSTRLEN];
    uint16_t port;
    bool one_shot;
    lkl_console_action_fn request_action;
    void *request_action_opaque;
    size_t ring_capacity;
    size_t viewer_queue_capacity;
    unsigned max_viewers;
    unsigned slow_seconds;
    uint16_t cols;
    uint16_t rows;
    unsigned active_viewers;
    unsigned char *ring;
    uint64_t ring_start;
    uint64_t ring_end;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    pthread_mutex_t input_lock;
    FILE *trace;
    struct console_viewer viewers[VIEWER_LIMIT];
    struct lkl_console_server_stats stats;
    struct lklfb_sha256 output_hash;
};

static const char terminal_html_prefix[] =
    "<!doctype html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,height=device-height,initial-scale=1\">"
    "<link rel=\"stylesheet\" href=\"/xterm.css?token=";
static const char terminal_html_middle[] =
    "\"><style>html,body{width:100%;height:100%;margin:0;background:#000;"
    "overflow:hidden}body{display:flex;flex-direction:column;color:#ddd;"
    "font:14px sans-serif}#controls{flex:0 0 auto;padding:4px;background:#181818}"
    "#terminal{width:100%;flex:1 1 auto;min-height:0}"
    "button{padding:4px 10px}</style></head><body><div id=\"controls\">"
    "<button id=\"desktop-start\" type=\"button\">Start desktop</button>"
    "<button id=\"desktop-stop\" type=\"button\">Stop desktop</button>"
    "<button id=\"stop-linux\" type=\"button\">Stop Linux</button>"
    "<span id=\"action-status\"></span></div><div id=\"terminal\"></div>"
    "<script src=\"/xterm.js?token=";
static const char terminal_html_suffix_a[] =
    "\"></script><script src=\"/addon-fit.js?token=";
static const char terminal_html_suffix_fit[] =
    "\"></script><script>const q=new URLSearchParams(location.search);"
    "const t=q.get('token')||'';const b=q.get('boot')||'";
static const char terminal_html_suffix_b[] =
    "';const term=new Terminal({cursorBlink:true,cols:120,rows:40,convertEol:true});"
    "const fit=new FitAddon.FitAddon();term.loadAddon(fit);"
    "term.open(document.getElementById('terminal'));fit.fit();term.focus();"
    "const old=sessionStorage.getItem('lkl-console-boot');"
    "let n=old===b?Number(sessionStorage.getItem('lkl-console-offset')||'0'):0;"
    "sessionStorage.setItem('lkl-console-boot',b);let delay=500,ws,resizeTimer;"
    "function sendSize(){if(ws&&ws.readyState===1)ws.send(JSON.stringify("
    "{type:'resize',cols:term.cols,rows:term.rows}))}"
    "function refit(){clearTimeout(resizeTimer);resizeTimer=setTimeout(()=>{"
    "fit.fit();sendSize()},50)}"
    "function connect(){const p=location.protocol==='https:'?'wss:':'ws:';"
    "ws=new WebSocket(p+'//'+location.host+'/ws?token='+encodeURIComponent(t)+"
    "'&from='+n+'&boot='+encodeURIComponent(b));ws.binaryType='arraybuffer';"
    "ws.onopen=()=>{delay=500;refit()};ws.onmessage=e=>{"
    "if(typeof e.data==='string'){document.getElementById('action-status').textContent=e.data;return;}"
    "const v=new DataView(e.data);"
    "if(v.byteLength<8)return;const o=Number(v.getBigUint64(0));"
    "const d=new Uint8Array(e.data,8);term.write(d);n=o+d.byteLength;"
    "sessionStorage.setItem('lkl-console-offset',String(n));};"
    "ws.onclose=()=>{setTimeout(connect,delay);delay=Math.min(delay*2,5000)};}"
    "term.onData(d=>{if(ws&&ws.readyState===1)ws.send(new TextEncoder().encode(d));});"
    "const buttons=[document.getElementById('desktop-start'),"
    "document.getElementById('desktop-stop'),document.getElementById('stop-linux')];"
    "const actionStatus=document.getElementById('action-status');"
    "async function action(path,pending){buttons.forEach(x=>x.disabled=true);"
    "actionStatus.textContent=' '+pending+'...';try{const r=await fetch(path+'?token='+"
    "encodeURIComponent(t),{method:'POST',headers:{'X-LKL-Launcher':'1'}});"
    "const m=await r.text();actionStatus.textContent=' '+m.trim();"
    "}catch(e){actionStatus.textContent=' request failed'}finally{"
    "buttons.forEach(x=>x.disabled=false)}}"
    "buttons[0].onclick=()=>action('/desktop/start','starting desktop');"
    "buttons[1].onclick=()=>action('/desktop/stop','stopping desktop');"
    "buttons[2].onclick=()=>action('/linux/stop','stopping Linux');"
    "addEventListener('resize',refit);addEventListener('orientationchange',refit);"
    "connect();</script></body></html>";

struct sha1_context {
    uint32_t state[5];
    uint64_t bytes;
    unsigned char block[64];
    size_t used;
};

static uint32_t
rol32(uint32_t value, unsigned shift)
{
    return (value << shift) | (value >> (32U - shift));
}

static void
sha1_transform(struct sha1_context *context, const unsigned char block[64])
{
    uint32_t words[80];
    for (unsigned index = 0; index < 16; index++)
        words[index] = (uint32_t)block[index * 4] << 24 |
            (uint32_t)block[index * 4 + 1] << 16 |
            (uint32_t)block[index * 4 + 2] << 8 | block[index * 4 + 3];
    for (unsigned index = 16; index < 80; index++)
        words[index] = rol32(words[index - 3] ^ words[index - 8] ^
            words[index - 14] ^ words[index - 16], 1);
    uint32_t a = context->state[0], b = context->state[1];
    uint32_t c = context->state[2], d = context->state[3];
    uint32_t e = context->state[4];
    for (unsigned index = 0; index < 80; index++) {
        uint32_t function, constant;
        if (index < 20) {
            function = (b & c) | (~b & d);
            constant = UINT32_C(0x5a827999);
        } else if (index < 40) {
            function = b ^ c ^ d;
            constant = UINT32_C(0x6ed9eba1);
        } else if (index < 60) {
            function = (b & c) | (b & d) | (c & d);
            constant = UINT32_C(0x8f1bbcdc);
        } else {
            function = b ^ c ^ d;
            constant = UINT32_C(0xca62c1d6);
        }
        uint32_t next = rol32(a, 5) + function + e + constant + words[index];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = next;
    }
    context->state[0] += a;
    context->state[1] += b;
    context->state[2] += c;
    context->state[3] += d;
    context->state[4] += e;
}

static void
sha1_update(struct sha1_context *context, const void *data, size_t length)
{
    const unsigned char *bytes = data;
    context->bytes += length;
    while (length != 0) {
        size_t amount = sizeof(context->block) - context->used;
        if (amount > length)
            amount = length;
        memcpy(context->block + context->used, bytes, amount);
        context->used += amount;
        bytes += amount;
        length -= amount;
        if (context->used == sizeof(context->block)) {
            sha1_transform(context, context->block);
            context->used = 0;
        }
    }
}

static void
sha1_finish(struct sha1_context *context, unsigned char digest[20])
{
    uint64_t bits = context->bytes * 8U;
    unsigned char marker = 0x80;
    unsigned char zero = 0;
    sha1_update(context, &marker, 1);
    while (context->used != 56)
        sha1_update(context, &zero, 1);
    unsigned char length[8];
    for (unsigned index = 0; index < 8; index++)
        length[index] = (unsigned char)(bits >> ((7U - index) * 8U));
    sha1_update(context, length, sizeof(length));
    for (unsigned index = 0; index < 5; index++) {
        digest[index * 4] = (unsigned char)(context->state[index] >> 24);
        digest[index * 4 + 1] = (unsigned char)(context->state[index] >> 16);
        digest[index * 4 + 2] = (unsigned char)(context->state[index] >> 8);
        digest[index * 4 + 3] = (unsigned char)context->state[index];
    }
}

static void
sha1(const void *data, size_t length, unsigned char digest[20])
{
    struct sha1_context context = {
        .state = { UINT32_C(0x67452301), UINT32_C(0xefcdab89),
            UINT32_C(0x98badcfe), UINT32_C(0x10325476),
            UINT32_C(0xc3d2e1f0) }
    };
    sha1_update(&context, data, length);
    sha1_finish(&context, digest);
}

static void
base64(const unsigned char *source, size_t length, char *target)
{
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    while (length >= 3) {
        target[0] = alphabet[source[0] >> 2];
        target[1] = alphabet[((source[0] & 3U) << 4) | (source[1] >> 4)];
        target[2] = alphabet[((source[1] & 15U) << 2) | (source[2] >> 6)];
        target[3] = alphabet[source[2] & 63U];
        source += 3;
        length -= 3;
        target += 4;
    }
    if (length == 1) {
        target[0] = alphabet[source[0] >> 2];
        target[1] = alphabet[(source[0] & 3U) << 4];
        target[2] = target[3] = '=';
        target += 4;
    } else if (length == 2) {
        target[0] = alphabet[source[0] >> 2];
        target[1] = alphabet[((source[0] & 3U) << 4) | (source[1] >> 4)];
        target[2] = alphabet[(source[1] & 15U) << 2];
        target[3] = '=';
        target += 4;
    }
    *target = '\0';
}

static int
write_all(int descriptor, const void *buffer, size_t length)
{
    const unsigned char *bytes = buffer;
    while (length != 0) {
        ssize_t amount = write(descriptor, bytes, length);
        if (amount < 0 && errno == EINTR)
            continue;
        if (amount <= 0)
            return amount == 0 ? EIO : errno;
        bytes += (size_t)amount;
        length -= (size_t)amount;
    }
    return 0;
}

static int
read_all(int descriptor, void *buffer, size_t length)
{
    unsigned char *bytes = buffer;
    while (length != 0) {
        ssize_t amount = read(descriptor, bytes, length);
        if (amount < 0 && errno == EINTR)
            continue;
        if (amount <= 0)
            return amount == 0 ? ECONNRESET : errno;
        bytes += (size_t)amount;
        length -= (size_t)amount;
    }
    return 0;
}

static bool
secure_equal(const char *left, const char *right)
{
    size_t left_length = strlen(left), right_length = strlen(right);
    unsigned char difference = (unsigned char)(left_length ^ right_length);
    size_t count = left_length > right_length ? left_length : right_length;
    for (size_t index = 0; index < count; index++) {
        unsigned char a = index < left_length ? (unsigned char)left[index] : 0;
        unsigned char b = index < right_length ? (unsigned char)right[index] : 0;
        difference |= a ^ b;
    }
    return difference == 0;
}

static bool
header_value(const char *request, const char *name, char *value,
    size_t capacity)
{
    size_t name_length = strlen(name);
    const char *first_end = strstr(request, "\r\n");
    if (first_end == NULL)
        return false;
    const char *line = first_end + 2;
    while (*line != '\r' && *line != '\0') {
        const char *next = strstr(line, "\r\n");
        if (next == NULL)
            return false;
        if ((size_t)(next - line) > name_length &&
            strncasecmp(line, name, name_length) == 0 &&
            line[name_length] == ':') {
            const char *start = line + name_length + 1;
            while (*start == ' ' || *start == '\t')
                start++;
            size_t length = (size_t)(next - start);
            while (length != 0 &&
                (start[length - 1] == ' ' || start[length - 1] == '\t'))
                length--;
            if (length + 1 > capacity)
                return false;
            memcpy(value, start, length);
            value[length] = '\0';
            return true;
        }
        line = next + 2;
    }
    return false;
}

static int
http_response(int descriptor, int status, const char *type,
    const void *body, size_t length)
{
    char header[256];
    const char *reason = status == 200 ? "OK" : status == 202 ? "Accepted" :
        status == 400 ? "Bad Request" : status == 401 ? "Unauthorized" :
        status == 403 ? "Forbidden" : status == 404 ? "Not Found" :
        status == 405 ? "Method Not Allowed" : status == 409 ? "Conflict" :
        status == 500 ? "Internal Server Error" : status == 503 ?
        "Service Unavailable" : "Error";
    int amount = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n"
        "X-Content-Type-Options: nosniff\r\n\r\n",
        status, reason, type, length);
    if (amount < 0 || (size_t)amount >= sizeof(header))
        return EOVERFLOW;
    int result = write_all(descriptor, header, (size_t)amount);
    return result == 0 ? write_all(descriptor, body, length) : result;
}

static bool
token_from_target(const char *target, const char *expected)
{
    const char *query = strchr(target, '?');
    if (query == NULL)
        return false;
    query++;
    while (*query != '\0' && *query != ' ') {
        const char *end = strchr(query, '&');
        if (end == NULL)
            end = query + strcspn(query, " ");
        if ((size_t)(end - query) > 6 && strncmp(query, "token=", 6) == 0) {
            char supplied[TOKEN_CAPACITY];
            size_t length = (size_t)(end - query - 6);
            if (length >= sizeof(supplied))
                return false;
            memcpy(supplied, query + 6, length);
            supplied[length] = '\0';
            return secure_equal(supplied, expected);
        }
        query = *end == '&' ? end + 1 : end;
    }
    return false;
}

static int
serve_html(int descriptor, const struct lkl_console_server *server)
{
    size_t token_length = strlen(server->token);
    size_t boot_length = strlen(server->boot_id);
    size_t length = sizeof(terminal_html_prefix) - 1 + token_length +
        sizeof(terminal_html_middle) - 1 + token_length +
        sizeof(terminal_html_suffix_a) - 1 + token_length +
        sizeof(terminal_html_suffix_fit) - 1 + boot_length +
        sizeof(terminal_html_suffix_b) - 1;
    char *html = malloc(length);
    if (html == NULL)
        return ENOMEM;
    size_t offset = 0;
#define APPEND_TEXT(text, count) do { memcpy(html + offset, (text), (count)); offset += (count); } while (0)
    APPEND_TEXT(terminal_html_prefix, sizeof(terminal_html_prefix) - 1);
    APPEND_TEXT(server->token, token_length);
    APPEND_TEXT(terminal_html_middle, sizeof(terminal_html_middle) - 1);
    APPEND_TEXT(server->token, token_length);
    APPEND_TEXT(terminal_html_suffix_a, sizeof(terminal_html_suffix_a) - 1);
    APPEND_TEXT(server->token, token_length);
    APPEND_TEXT(terminal_html_suffix_fit,
        sizeof(terminal_html_suffix_fit) - 1);
    APPEND_TEXT(server->boot_id, boot_length);
    APPEND_TEXT(terminal_html_suffix_b, sizeof(terminal_html_suffix_b) - 1);
#undef APPEND_TEXT
    int result = http_response(descriptor, 200, "text/html; charset=utf-8",
        html, length);
    free(html);
    return result;
}

static int
websocket_upgrade(int descriptor, const char *key)
{
    static const char magic[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char combined[256], accept[32], response[256];
    size_t key_length = strlen(key);
    if (key_length == 0 || key_length + sizeof(magic) - 1 >= sizeof(combined))
        return EINVAL;
    memcpy(combined, key, key_length);
    memcpy(combined + key_length, magic, sizeof(magic) - 1);
    unsigned char digest[20];
    sha1(combined, key_length + sizeof(magic) - 1, digest);
    base64(digest, sizeof(digest), accept);
    int length = snprintf(response, sizeof(response),
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", accept);
    if (length < 0 || (size_t)length >= sizeof(response))
        return EOVERFLOW;
    return write_all(descriptor, response, (size_t)length);
}

static int
websocket_receive(int descriptor, unsigned char *payload, size_t *length,
    unsigned *opcode)
{
    unsigned char header[2], mask[4];
    int result = read_all(descriptor, header, sizeof(header));
    if (result != 0)
        return result;
    if ((header[0] & 0x80U) == 0 || (header[1] & 0x80U) == 0)
        return EPROTO;
    *opcode = header[0] & 15U;
    uint64_t amount = header[1] & 127U;
    if (amount == 126) {
        unsigned char extended[2];
        if ((result = read_all(descriptor, extended, sizeof(extended))) != 0)
            return result;
        amount = (uint64_t)extended[0] << 8 | extended[1];
    } else if (amount == 127) {
        unsigned char extended[8];
        if ((result = read_all(descriptor, extended, sizeof(extended))) != 0)
            return result;
        amount = 0;
        for (unsigned index = 0; index < 8; index++)
            amount = amount << 8 | extended[index];
    }
    if (amount > FRAME_CAPACITY)
        return EMSGSIZE;
    if ((result = read_all(descriptor, mask, sizeof(mask))) != 0 ||
        (result = read_all(descriptor, payload, (size_t)amount)) != 0)
        return result;
    for (size_t index = 0; index < (size_t)amount; index++)
        payload[index] ^= mask[index & 3U];
    *length = (size_t)amount;
    return 0;
}

static uint64_t
monotonic_milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000) +
        (uint64_t)now.tv_nsec / UINT64_C(1000000);
}

static void
ring_append(struct lkl_console_server *server, const unsigned char *bytes,
    size_t length)
{
    if (length == 0)
        return;
    pthread_mutex_lock(&server->lock);
    uint64_t new_end = server->ring_end + (uint64_t)length;
    size_t keep = length > server->ring_capacity ?
        server->ring_capacity : length;
    const unsigned char *source = bytes + length - keep;
    uint64_t first_offset = new_end - keep;
    size_t position = (size_t)(first_offset % server->ring_capacity);
    size_t first = server->ring_capacity - position;
    if (first > keep)
        first = keep;
    memcpy(server->ring + position, source, first);
    memcpy(server->ring, source + first, keep - first);
    server->ring_end = new_end;
    if (server->ring_end - server->ring_start > server->ring_capacity)
        server->ring_start = server->ring_end - server->ring_capacity;
    lklfb_sha256_update(&server->output_hash, bytes, length);
    server->stats.output_bytes += length;
    pthread_cond_broadcast(&server->changed);
    pthread_mutex_unlock(&server->lock);
}

void
lkl_console_server_append_log(struct lkl_console_server *server,
    const void *bytes, size_t length)
{
    ring_append(server, bytes, length);
}

static int
native_console(struct lkl_console_server *server, uint32_t flags,
    void *bytes, uint32_t length, uint32_t timeout, uint32_t *done)
{
    struct lkl_ctl_console_args a = { .size = sizeof(a), .flags = flags,
        .buf = bytes, .buf_len = length, .timeout_ms = timeout };
    if (syscall(server->ctl_number, LKL_CTL_CONSOLE, &a) == -1)
        return errno;
    if (a.out_len > length)
        return EPROTO;
    *done = a.out_len;
    return 0;
}

static void *
native_source_thread(void *opaque)
{
    struct console_source *source = opaque;
    struct lkl_console_server *server = source->server;
    struct lkl_kobs observer = { .ctl_number = server->ctl_number };
    unsigned char bytes[4096];
    while (!atomic_load_explicit(&server->stopping, memory_order_acquire)) {
        uint32_t count = 0, lost = 0;
        int error;
        if (source->kernel) {
            error = lkl_kobs_read(&observer, bytes, sizeof(bytes), &count, &lost);
            if (error == EBUSY) {
                usleep(2000);
                continue;
            }
            if (lost != 0 && server->trace != NULL)
                fprintf(server->trace, "{\"log_lost_bytes\":%u}\n", lost);
        } else {
            error = native_console(server, LKL_CONSOLE_READ_OUT,
                bytes, sizeof(bytes), 100, &count);
        }
        if (error != 0) {
            pthread_mutex_lock(&server->lock);
            if (server->stats.error == 0)
                server->stats.error = error;
            pthread_mutex_unlock(&server->lock);
            break;
        }
        ring_append(server, bytes, count);
        if (source->kernel) {
            if (count != 0 && server->trace != NULL) {
                (void)fwrite(bytes, 1, count, server->trace);
                (void)fflush(server->trace);
            }
            if (count == 0)
                usleep(2000);
        } else {
            do {
                error = native_console(server, LKL_CONSOLE_READ_ERR,
                    bytes, sizeof(bytes), 0, &count);
                if (error == 0)
                    ring_append(server, bytes, count);
            } while (error == 0 && count == sizeof(bytes) &&
                !atomic_load_explicit(&server->stopping, memory_order_acquire));
            if (error != 0) {
                pthread_mutex_lock(&server->lock);
                if (server->stats.error == 0)
                    server->stats.error = error;
                pthread_mutex_unlock(&server->lock);
                break;
            }
        }
    }
    atomic_store_explicit(&source->finished, true, memory_order_release);
    return NULL;
}

static int
console_send_input(struct lkl_console_server *server,
    const unsigned char *bytes, size_t length)
{
    int result = 0;
    uint64_t deadline = monotonic_milliseconds() +
        (uint64_t)server->slow_seconds * 1000;
    pthread_mutex_lock(&server->input_lock);
    while (length != 0 &&
        !atomic_load_explicit(&server->stopping, memory_order_acquire)) {
        uint64_t now = monotonic_milliseconds();
        if (now >= deadline) { result = ETIMEDOUT; break; }
        uint32_t done = 0;
        uint32_t amount = length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
        uint32_t timeout = deadline - now > 250 ? 250 : (uint32_t)(deadline - now);
        result = native_console(server, LKL_CONSOLE_WRITE_IN | LKL_CONSOLE_TTY,
            (void *)bytes, amount, timeout, &done);
        if (result == EINTR || result == EAGAIN || result == EWOULDBLOCK || result == EBUSY) {
            result = 0;
            usleep(1000);
            continue;
        }
        if (result != 0)
            break;
        bytes += done;
        length -= done;
        if (done == 0)
            usleep(1000);
    }
    if (length != 0 && result == 0)
        result = ECANCELED;
    pthread_mutex_unlock(&server->input_lock);
    return result;
}

static int
console_send_resize(struct lkl_console_server *server, unsigned cols,
    unsigned rows)
{
    if (cols < 2 || cols > 500 || rows < 1 || rows > 200)
        return EINVAL;
    struct lkl_ctl_console_args a = { .size = sizeof(a),
        .flags = LKL_CONSOLE_WINSIZE, .ws_rows = (lkl_u16)rows,
        .ws_cols = (lkl_u16)cols };
    pthread_mutex_lock(&server->input_lock);
    int result = syscall(server->ctl_number, LKL_CTL_CONSOLE, &a) == -1 ? errno : 0;
    pthread_mutex_unlock(&server->input_lock);
    if (result == 0) {
        pthread_mutex_lock(&server->lock);
        server->cols = (uint16_t)cols;
        server->rows = (uint16_t)rows;
        if (server->trace != NULL)
            fprintf(server->trace,
                "{\"event\":\"lkl_console_resize\",\"cols\":%u,"
                "\"rows\":%u,\"policy\":\"most-recent-viewer\"}\n",
                cols, rows);
        pthread_mutex_unlock(&server->lock);
    }
    return result;
}

static int
parse_resize(struct lkl_console_server *server,
    const unsigned char *payload, size_t length)
{
    char message[96];
    if (length == 0 || length >= sizeof(message))
        return EPROTO;
    memcpy(message, payload, length);
    message[length] = '\0';
    unsigned cols, rows;
    int consumed = 0;
    if (sscanf(message,
        "{\"type\":\"resize\",\"cols\":%u,\"rows\":%u}%n",
        &cols, &rows, &consumed) != 2 || consumed != (int)length)
        return EPROTO;
    return console_send_resize(server, cols, rows);
}

static bool
viewer_over_queue(struct console_viewer *viewer)
{
    struct lkl_console_server *server = viewer->server;
    pthread_mutex_lock(&server->lock);
    bool overflow = server->ring_end - viewer->offset >
        server->viewer_queue_capacity;
    pthread_mutex_unlock(&server->lock);
    return overflow;
}

static int
viewer_send_bytes(struct console_viewer *viewer, const void *data,
    size_t length)
{
    const unsigned char *bytes = data;
    while (length != 0) {
        ssize_t amount = send(viewer->descriptor, bytes, length,
#ifdef MSG_NOSIGNAL
            MSG_DONTWAIT | MSG_NOSIGNAL
#else
            MSG_DONTWAIT
#endif
        );
        if (amount > 0) {
            bytes += amount;
            length -= (size_t)amount;
            viewer->last_progress_ms = monotonic_milliseconds();
            continue;
        }
        if (amount < 0 && errno == EINTR)
            continue;
        if (amount < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            return errno;
        uint64_t now = monotonic_milliseconds();
        if (viewer_over_queue(viewer) ||
            now - viewer->last_progress_ms >=
            (uint64_t)viewer->server->slow_seconds * UINT64_C(1000))
            return ETIMEDOUT;
        struct pollfd descriptor = {
            .fd = viewer->descriptor, .events = POLLOUT
        };
        int ready = poll(&descriptor, 1, 100);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            return errno;
        if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            return ECONNRESET;
    }
    return 0;
}

static int
viewer_send_frame(struct console_viewer *viewer, unsigned opcode,
    const void *data, size_t length)
{
    unsigned char header[10];
    size_t header_length;
    header[0] = (unsigned char)(0x80U | opcode);
    if (length < 126) {
        header[1] = (unsigned char)length;
        header_length = 2;
    } else if (length <= UINT16_MAX) {
        header[1] = 126;
        header[2] = (unsigned char)(length >> 8);
        header[3] = (unsigned char)length;
        header_length = 4;
    } else {
        header[1] = 127;
        for (unsigned index = 0; index < 8; index++)
            header[2 + index] = (unsigned char)((uint64_t)length >>
                ((7U - index) * 8U));
        header_length = 10;
    }
    int result = viewer_send_bytes(viewer, header, header_length);
    return result == 0 ? viewer_send_bytes(viewer, data, length) : result;
}

static int
viewer_send_output(struct console_viewer *viewer, uint64_t offset,
    const unsigned char *bytes, size_t length)
{
    unsigned char payload[FRAME_CAPACITY];
    if (length + 8 > sizeof(payload))
        return EMSGSIZE;
    for (unsigned index = 0; index < 8; index++)
        payload[index] = (unsigned char)(offset >> ((7U - index) * 8U));
    memcpy(payload + 8, bytes, length);
    return viewer_send_frame(viewer, 2, payload, length + 8);
}

static int
viewer_send_ring(struct console_viewer *viewer)
{
    struct lkl_console_server *server = viewer->server;
    unsigned char bytes[FRAME_CAPACITY - 8];
    uint64_t offset;
    size_t length;

    pthread_mutex_lock(&server->lock);
    if (viewer->offset < server->ring_start) {
        viewer->gap_pending = true;
        viewer->gap_bytes = server->ring_start - viewer->offset;
        viewer->offset = server->ring_start;
    }
    offset = viewer->offset;
    uint64_t available = server->ring_end - offset;
    length = available > sizeof(bytes) ? sizeof(bytes) : (size_t)available;
    size_t position = (size_t)(offset % server->ring_capacity);
    size_t first = server->ring_capacity - position;
    if (first > length)
        first = length;
    memcpy(bytes, server->ring + position, first);
    memcpy(bytes + first, server->ring, length - first);
    pthread_mutex_unlock(&server->lock);

    if (viewer->gap_pending) {
        char notice[96];
        int amount = snprintf(notice, sizeof(notice),
            "\r\n[console: %" PRIu64 " bytes not retained]\r\n",
            viewer->gap_bytes);
        viewer->gap_pending = false;
        if (amount > 0 && (size_t)amount < sizeof(notice) &&
            offset >= (uint64_t)amount) {
            int result = viewer_send_output(viewer,
                offset - (uint64_t)amount, (const unsigned char *)notice,
                (size_t)amount);
            if (result != 0)
                return result;
        }
    }
    if (length == 0)
        return 0;
    int result = viewer_send_output(viewer, offset, bytes, length);
    if (result == 0)
        viewer->offset += length;
    return result;
}

static void
viewer_release(struct console_viewer *viewer, int result)
{
    struct lkl_console_server *server = viewer->server;
    if (result == ETIMEDOUT) {
        pthread_mutex_lock(&server->lock);
        server->stats.dropped_slow_viewers++;
        pthread_mutex_unlock(&server->lock);
    }
    if (result == 0)
        (void)viewer_send_frame(viewer, 8, NULL, 0);
    close(viewer->descriptor);
    viewer->descriptor = -1;
    if (server->one_shot) {
        uint32_t done;
        int error = native_console(server, LKL_CONSOLE_HUP_IN, NULL, 0, 0, &done);
        if (error != 0) {
            pthread_mutex_lock(&server->lock);
            if (server->stats.error == 0) server->stats.error = error;
            pthread_mutex_unlock(&server->lock);
        }
    }
    pthread_mutex_lock(&server->lock);
    viewer->active = false;
    server->active_viewers--;
    if (server->trace != NULL)
        fprintf(server->trace,
            "{\"event\":\"lkl_console_detached\",\"viewers\":%u,"
            "\"offset\":%" PRIu64 ",\"result\":%d}\n",
            server->active_viewers, viewer->offset, result);
    pthread_cond_broadcast(&server->changed);
    pthread_mutex_unlock(&server->lock);
}

static void *
viewer_thread(void *opaque)
{
    struct console_viewer *viewer = opaque;
    struct lkl_console_server *server = viewer->server;
    unsigned char input[FRAME_CAPACITY];
    int result = 0;
    viewer->last_progress_ms = monotonic_milliseconds();
    viewer->last_ping_ms = viewer->last_progress_ms;
    viewer->last_pong_ms = viewer->last_progress_ms;
    for (;;) {
        uint64_t offset_before_send = viewer->offset;
        result = viewer_send_ring(viewer);
        if (result != 0)
            break;
        if (atomic_load_explicit(&server->stopping, memory_order_acquire)) {
            pthread_mutex_lock(&server->lock);
            bool drained = atomic_load_explicit(&server->sources_drained, memory_order_acquire) &&
                viewer->offset == server->ring_end;
            pthread_mutex_unlock(&server->lock);
            if (drained)
                break;
            usleep(1000);
            continue;
        }
        uint64_t now = monotonic_milliseconds();
        if (now - viewer->last_ping_ms >= UINT64_C(15000)) {
            result = viewer_send_frame(viewer, 9, NULL, 0);
            if (result != 0)
                break;
            viewer->last_ping_ms = now;
        }
        if (now - viewer->last_pong_ms >=
            (uint64_t)server->slow_seconds * UINT64_C(1000)) {
            result = ETIMEDOUT;
            break;
        }
        struct pollfd descriptor = {
            .fd = viewer->descriptor, .events = POLLIN
        };
        int ready = poll(&descriptor, 1,
            viewer->offset == offset_before_send ? 50 : 0);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0) {
            result = errno;
            break;
        }
        if ((descriptor.revents & POLLIN) != 0) {
            size_t length;
            unsigned opcode;
            result = websocket_receive(viewer->descriptor, input, &length,
                &opcode);
            if (result != 0)
                break;
            if (opcode == 8) {
                result = 0;
                break;
            }
            if (opcode == 9) {
                result = viewer_send_frame(viewer, 10, input, length);
                if (result != 0)
                    break;
            } else if (opcode == 10) {
                viewer->last_pong_ms = monotonic_milliseconds();
            } else if (opcode == 1) {
                result = parse_resize(server, input, length);
                if (result != 0) {
                    pthread_mutex_lock(&server->lock);
                    if (server->stats.error == 0) server->stats.error = result;
                    pthread_mutex_unlock(&server->lock);
                    break;
                }
            } else if (opcode == 2) {
                result = console_send_input(server, input, length);
                if (result != 0) {
                    pthread_mutex_lock(&server->lock);
                    if (server->stats.error == 0) server->stats.error = result;
                    pthread_mutex_unlock(&server->lock);
                    break;
                }
                pthread_mutex_lock(&server->lock);
                server->stats.input_bytes += length;
                pthread_mutex_unlock(&server->lock);
            } else {
                result = EPROTO;
                break;
            }
        }
        if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            break;
    }
    viewer_release(viewer, result);
    return NULL;
}

static int
read_http_request(int descriptor, char request[HTTP_CAPACITY])
{
    size_t used = 0;
    while (used + 1 < HTTP_CAPACITY) {
        ssize_t amount = read(descriptor, request + used,
            HTTP_CAPACITY - used - 1);
        if (amount < 0 && errno == EINTR)
            continue;
        if (amount <= 0)
            return amount == 0 ? ECONNRESET : errno;
        used += (size_t)amount;
        request[used] = '\0';
        if (strstr(request, "\r\n\r\n") != NULL)
            return 0;
    }
    return EMSGSIZE;
}

static bool
query_value(const char *target, const char *name, char *value, size_t capacity)
{
    const char *query = strchr(target, '?');
    size_t name_length = strlen(name);
    if (query == NULL)
        return false;
    query++;
    while (*query != '\0' && *query != ' ') {
        const char *end = strchr(query, '&');
        if (end == NULL)
            end = query + strcspn(query, " ");
        const char *equals = memchr(query, '=', (size_t)(end - query));
        if (equals != NULL && (size_t)(equals - query) == name_length &&
            memcmp(query, name, name_length) == 0) {
            size_t length = (size_t)(end - equals - 1);
            if (length + 1 > capacity)
                return false;
            memcpy(value, equals + 1, length);
            value[length] = '\0';
            return true;
        }
        query = *end == '&' ? end + 1 : end;
    }
    return false;
}

static struct console_viewer *
reserve_viewer(struct lkl_console_server *server, int client,
    const char *target)
{
    char from_text[32], boot[BOOT_ID_CAPACITY];
    char *end = NULL;
    uint64_t from = 0;
    bool have_from = query_value(target, "from", from_text,
        sizeof(from_text));
    if (have_from) {
        errno = 0;
        from = strtoull(from_text, &end, 10);
        have_from = errno == 0 && end != from_text && *end == '\0';
    }
    bool have_boot = query_value(target, "boot", boot, sizeof(boot));
    pthread_mutex_lock(&server->lock);
    if (server->active_viewers >= server->max_viewers) {
        server->stats.refused_viewers++;
        pthread_mutex_unlock(&server->lock);
        return NULL;
    }
    struct console_viewer *viewer = NULL;
    for (unsigned index = 0; index < server->max_viewers; index++) {
        if (!server->viewers[index].active) {
            viewer = &server->viewers[index];
            break;
        }
    }
    if (viewer == NULL) {
        server->stats.refused_viewers++;
        pthread_mutex_unlock(&server->lock);
        return NULL;
    }
    memset(viewer, 0, sizeof(*viewer));
    viewer->server = server;
    viewer->descriptor = client;
    viewer->active = true;
    if (have_from && have_boot && strcmp(boot, server->boot_id) == 0 &&
        from >= server->ring_start && from <= server->ring_end) {
        viewer->offset = from;
    } else {
        viewer->offset = server->ring_start;
        viewer->gap_pending = server->ring_start != 0;
        viewer->gap_bytes = server->ring_start;
    }
    server->active_viewers++;
    server->stats.authenticated_websockets++;
    if (server->trace != NULL)
        fprintf(server->trace,
            "{\"event\":\"lkl_console_attached\",\"viewers\":%u,"
            "\"offset\":%" PRIu64 "}\n",
            server->active_viewers, viewer->offset);
    pthread_mutex_unlock(&server->lock);
    return viewer;
}

static void
cancel_viewer(struct console_viewer *viewer)
{
    struct lkl_console_server *server = viewer->server;
    pthread_mutex_lock(&server->lock);
    viewer->active = false;
    viewer->descriptor = -1;
    server->active_viewers--;
    pthread_cond_broadcast(&server->changed);
    pthread_mutex_unlock(&server->lock);
}

static int
handle_http(struct lkl_console_server *server, int client,
    struct console_viewer **viewer_out)
{
    char request[HTTP_CAPACITY], target[1024];
    *viewer_out = NULL;
    int result = read_http_request(client, request);
    if (result != 0)
        return result;
    const char *method;
    size_t method_length;
    if (strncmp(request, "GET ", 4) == 0) {
        method = "GET";
        method_length = 3;
    } else if (strncmp(request, "POST ", 5) == 0) {
        method = "POST";
        method_length = 4;
    } else {
        return http_response(client, 405, "text/plain",
            "method not allowed\n", 19);
    }
    char *space = strchr(request, ' ');
    if (space != request + method_length)
        return http_response(client, 400, "text/plain", "bad request\n", 12);
    char *target_start = space + 1;
    char *target_end = strchr(target_start, ' ');
    if (target_end == NULL ||
        (size_t)(target_end - target_start) >= sizeof(target))
        return http_response(client, 400, "text/plain", "bad request\n", 12);
    memcpy(target, target_start, (size_t)(target_end - target_start));
    target[target_end - target_start] = '\0';
    if (!token_from_target(target, server->token))
        return http_response(client, 401, "text/plain", "unauthorized\n", 13);
    char path[sizeof(target)];
    memcpy(path, target, strlen(target) + 1);
    char *query = strchr(path, '?');
    if (query != NULL)
        *query = '\0';
    enum lkl_console_action action = 0;
    const char *accepted = NULL;
    if (strcmp(path, "/desktop/start") == 0) {
        action = LKL_CONSOLE_DESKTOP_START;
        accepted = "desktop starting\n";
    } else if (strcmp(path, "/desktop/stop") == 0) {
        action = LKL_CONSOLE_DESKTOP_STOP;
        accepted = "desktop stopping\n";
    } else if (strcmp(path, "/linux/stop") == 0) {
        action = LKL_CONSOLE_LINUX_STOP;
        accepted = "Linux stopping\n";
    }
    if (action != 0) {
        if (strcmp(method, "POST") != 0)
            return http_response(client, 405, "text/plain",
                "method not allowed\n", 19);
        char csrf[8];
        if (!header_value(request, "X-LKL-Launcher", csrf, sizeof(csrf)) ||
            strcmp(csrf, "1") != 0)
            return http_response(client, 403, "text/plain",
                "forbidden\n", 10);
        if (server->request_action == NULL)
            return http_response(client, 409, "text/plain",
                "action unavailable\n", 19);
        result = server->request_action(server->request_action_opaque, action);
        if (result != 0)
            return http_response(client, 500, "text/plain",
                "action failed\n", 14);
        return http_response(client, 202, "text/plain", accepted,
            strlen(accepted));
    }
    if (strcmp(method, "GET") != 0)
        return http_response(client, 405, "text/plain",
            "method not allowed\n", 19);
    if (strcmp(path, "/") == 0)
        return serve_html(client, server);
    if (strcmp(path, "/xterm.js") == 0)
        return http_response(client, 200, "text/javascript; charset=utf-8",
            lkl_xterm_js_start,
            (size_t)(lkl_xterm_js_end - lkl_xterm_js_start));
    if (strcmp(path, "/addon-fit.js") == 0)
        return http_response(client, 200,
            "text/javascript; charset=utf-8", lkl_xterm_fit_js_start,
            (size_t)(lkl_xterm_fit_js_end - lkl_xterm_fit_js_start));
    if (strcmp(path, "/xterm.css") == 0)
        return http_response(client, 200, "text/css; charset=utf-8",
            lkl_xterm_css_start,
            (size_t)(lkl_xterm_css_end - lkl_xterm_css_start));
    if (strcmp(path, "/ws") == 0) {
        char upgrade[32], key[128];
        if (!header_value(request, "Upgrade", upgrade, sizeof(upgrade)) ||
            strcasecmp(upgrade, "websocket") != 0 ||
            !header_value(request, "Sec-WebSocket-Key", key, sizeof(key)))
            return http_response(client, 400, "text/plain",
                "bad websocket\n", 14);
        struct console_viewer *viewer = reserve_viewer(server, client, target);
        if (viewer == NULL)
            return http_response(client, 503, "text/plain",
                "viewer limit\n", 13);
        result = websocket_upgrade(client, key);
        if (result != 0) {
            cancel_viewer(viewer);
            return result;
        }
        *viewer_out = viewer;
        return 0;
    }
    return http_response(client, 404, "text/plain", "not found\n", 10);
}

static void *
server_thread(void *opaque)
{
    struct lkl_console_server *server = opaque;
    console_startup_phase("server-thread-running", 0);
    while (!atomic_load_explicit(&server->stopping, memory_order_acquire)) {
        struct pollfd listeners[2];
        for (size_t index = 0; index < server->listener_count; index++) {
            listeners[index].fd = server->listeners[index];
            listeners[index].events = POLLIN;
            listeners[index].revents = 0;
        }
        int ready = poll(listeners, (nfds_t)server->listener_count, 250);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0) {
            server->stats.error = errno;
            break;
        }
        if (ready > 0)
            console_startup_phase("server-poll-ready", 0);
        for (size_t index = 0; index < server->listener_count; index++) {
            if ((listeners[index].revents & POLLIN) == 0)
                continue;
            console_startup_phase("server-accept-begin", 0);
            int client = accept(listeners[index].fd, NULL, NULL);
            if (client < 0)
                continue;
            console_startup_phase("server-accept-end", 0);
#ifdef SO_NOSIGPIPE
            int enabled = 1;
            (void)setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &enabled,
                sizeof(enabled));
#endif
            struct console_viewer *viewer;
            console_startup_phase("server-http-begin", 0);
            int result = handle_http(server, client, &viewer);
            console_startup_phase("server-http-end", result);
            if (result == 0 && viewer != NULL) {
                console_startup_phase("viewer-thread-begin", 0);
                result = console_thread_create(&viewer->thread, viewer_thread,
                    viewer);
                console_startup_phase("viewer-thread-end", result);
                if (result == 0) {
                    (void)pthread_detach(viewer->thread);
                    continue;
                }
                cancel_viewer(viewer);
            }
            close(client);
            if (result != 0 && result != ECONNRESET && result != EPIPE &&
                result != EINVAL)
                server->stats.error = result;
        }
    }
    atomic_store_explicit(&server->thread_finished, true,
        memory_order_release);
    return NULL;
}

static bool
valid_identifier(const char *value, size_t capacity, size_t minimum)
{
    if (value == NULL)
        return false;
    size_t length = strlen(value);
    if (length < minimum || length >= capacity)
        return false;
    for (size_t index = 0; index < length; index++) {
        unsigned char character = (unsigned char)value[index];
        if ((character < 'A' || character > 'Z') &&
            (character < 'a' || character > 'z') &&
            (character < '0' || character > '9') && character != '-' &&
            character != '_' && character != '.' && character != '~')
            return false;
    }
    return true;
}

static int
open_listener(const char *bind_address, uint16_t port)
{
    struct sockaddr_in address = {
        .sin_family = AF_INET, .sin_port = htons(port)
    };
    if (inet_pton(AF_INET, bind_address, &address.sin_addr) != 1)
        return -EINVAL;
    int descriptor = socket(AF_INET, SOCK_STREAM, 0);
    if (descriptor < 0)
        return -errno;
    int enabled = 1;
    (void)setsockopt(descriptor, SOL_SOCKET, SO_REUSEADDR, &enabled,
        sizeof(enabled));
#ifdef SO_NOSIGPIPE
    (void)setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &enabled,
        sizeof(enabled));
#endif
    if (bind(descriptor, (const struct sockaddr *)&address,
        sizeof(address)) != 0 || listen(descriptor, 16) != 0) {
        int error = errno;
        close(descriptor);
        return -error;
    }
    return descriptor;
}

int
lkl_console_server_start_native(const struct lkl_console_server_config *config,
    int ctl_number, struct lkl_console_server **out)
{
    struct lkl_console_server *server;
    const char *bind_policy;
    bool lock_ready = false, changed_ready = false, input_lock_ready = false;
    bool threads_stopped = true;
    int error = 0;
    console_startup_phase("entry", 0);

    if (config == NULL || out == NULL || ctl_number <= 0 || config->port == 0 ||
        !valid_identifier(config->token, TOKEN_CAPACITY, 16) ||
        (config->boot_id != NULL &&
        !valid_identifier(config->boot_id, BOOT_ID_CAPACITY, 1)))
        return EINVAL;
    uint32_t ring_kib = config->ring_kib == 0 ?
        DEFAULT_RING_KIB : config->ring_kib;
    uint32_t queue_kib = config->viewer_queue_kib == 0 ?
        DEFAULT_QUEUE_KIB : config->viewer_queue_kib;
    uint32_t max_viewers = config->max_viewers == 0 ?
        DEFAULT_MAX_VIEWERS : config->max_viewers;
    uint32_t slow_seconds = config->slow_seconds == 0 ?
        DEFAULT_SLOW_SECONDS : config->slow_seconds;
    uint32_t cols = config->default_cols == 0 ?
        DEFAULT_COLS : config->default_cols;
    uint32_t rows = config->default_rows == 0 ?
        DEFAULT_ROWS : config->default_rows;
    if (ring_kib > 64U * 1024U || queue_kib > ring_kib ||
        max_viewers > VIEWER_LIMIT || max_viewers == 0 ||
        slow_seconds > 300U || cols < 2 || cols > 500 ||
        rows < 1 || rows > 200)
        return EINVAL;
    bind_policy = config->bind_policy;
    if (bind_policy == NULL || bind_policy[0] == '\0') {
#ifdef __PROSPERO__
        bind_policy = "lan";
#else
        bind_policy = "loopback";
#endif
    }
    const char *bind_address = strcmp(bind_policy, "loopback") == 0 ?
        "127.0.0.1" : strcmp(bind_policy, "lan") == 0 ?
        "0.0.0.0" : bind_policy;
    struct in_addr checked_address;
    if (inet_pton(AF_INET, bind_address, &checked_address) != 1)
        return EINVAL;

    server = calloc(1, sizeof(*server));
    if (server == NULL)
        return ENOMEM;
    atomic_init(&server->stopping, false);
    atomic_init(&server->sources_drained, false);
    atomic_init(&server->thread_finished, false);
    for (size_t index = 0; index < 2; index++)
        atomic_init(&server->sources[index].finished, false);
    for (size_t index = 0; index < 2; index++)
        server->listeners[index] = -1;
    for (size_t index = 0; index < VIEWER_LIMIT; index++)
        server->viewers[index].descriptor = -1;
    server->port = config->port;
    server->trace = config->trace;
    server->ctl_number = ctl_number;
    server->one_shot = config->one_shot;
    server->request_action = config->request_action;
    server->request_action_opaque = config->request_action_opaque;
    server->ring_capacity = (size_t)ring_kib * 1024U;
    server->viewer_queue_capacity = (size_t)queue_kib * 1024U;
    server->max_viewers = max_viewers;
    server->slow_seconds = slow_seconds;
    server->cols = (uint16_t)cols;
    server->rows = (uint16_t)rows;
    server->ring = malloc(server->ring_capacity);
    if (server->ring == NULL) {
        error = ENOMEM;
        goto failed;
    }
    memcpy(server->token, config->token, strlen(config->token) + 1);
    const char *boot_id = config->boot_id == NULL ? "boot" : config->boot_id;
    memcpy(server->boot_id, boot_id, strlen(boot_id) + 1);
    memcpy(server->bind_address, bind_address, strlen(bind_address) + 1);
    lklfb_sha256_init(&server->output_hash);
    error = pthread_mutex_init(&server->lock, NULL);
    if (error != 0)
        goto failed;
    lock_ready = true;
    error = pthread_cond_init(&server->changed, NULL);
    if (error != 0)
        goto failed;
    changed_ready = true;
    error = pthread_mutex_init(&server->input_lock, NULL);
    if (error != 0)
        goto failed;
    input_lock_ready = true;

    console_startup_phase("locks", 0);
    console_startup_phase("listener-begin", 0);
    int listener = open_listener(bind_address, config->port);
    if (listener < 0) {
        error = -listener;
        goto failed;
    }
    console_startup_phase("listener-end", 0);
    server->listeners[server->listener_count++] = listener;
    if (strcmp(bind_address, "0.0.0.0") != 0 &&
        strcmp(bind_address, "127.0.0.1") != 0) {
        listener = open_listener("127.0.0.1", config->port);
        if (listener < 0) {
            error = -listener;
            goto failed;
        }
        server->listeners[server->listener_count++] = listener;
    }
    error = console_send_resize(server, cols, rows);
    if (error != 0)
        goto failed;
    server->sources[0].server = server;
    server->sources[1].server = server;
    server->sources[1].kernel = true;
    for (size_t index = 0; index < 2; index++) {
        if (index == 1 && config->external_logs)
            continue;
        console_startup_phase(index == 0 ? "source-thread-0-begin" :
            "source-thread-1-begin", 0);
        error = console_thread_create(&server->sources[index].thread,
            native_source_thread, &server->sources[index]);
        if (error != 0)
            goto failed;
        server->sources[index].started = true;
        console_startup_phase(index == 0 ? "source-thread-0-end" :
            "source-thread-1-end", 0);
    }
    console_startup_phase("server-thread-begin", 0);
    error = console_thread_create(&server->thread, server_thread, server);
    if (error != 0)
        goto failed;
    server->thread_started = true;
    console_startup_phase("server-thread-end", 0);
    *out = server;
    if (server->trace != NULL)
        fprintf(server->trace,
            "{\"event\":\"lkl_console_listen\",\"bind_policy\":\"%s\","
            "\"bind\":\"%s\",\"port\":%u,\"boot\":\"%s\","
            "\"ring_bytes\":%zu,\"max_viewers\":%u}\n",
            bind_policy, server->bind_address, server->port, server->boot_id,
            server->ring_capacity, server->max_viewers);
    return 0;

failed:
    atomic_store_explicit(&server->stopping, true, memory_order_release);
    for (size_t index = 0; index < 2; index++) {
        if (!server->sources[index].started)
            continue;
        if (thread_finished(&server->sources[index].finished))
            pthread_join(server->sources[index].thread, NULL);
        else
            threads_stopped = false;
    }
    for (size_t index = 0; index < server->listener_count; index++)
        close(server->listeners[index]);
    if (!threads_stopped)
        return ETIMEDOUT;
    if (input_lock_ready)
        pthread_mutex_destroy(&server->input_lock);
    if (changed_ready)
        pthread_cond_destroy(&server->changed);
    if (lock_ready)
        pthread_mutex_destroy(&server->lock);
    memset(server->token, 0, sizeof(server->token));
    free(server->ring);
    free(server);
    return error;
}

/* Called after the source threads have stopped: no final fixture output may
 * be discarded merely because WAIT completed before the next relay poll. */
static int
drain_console(struct lkl_console_server *server)
{
    unsigned char bytes[4096];
    uint64_t deadline = monotonic_milliseconds() + SHUTDOWN_WAIT_MS;
    for (;;) {
        uint32_t total = 0;
        for (unsigned n = 0; n < 2; n++) {
            uint32_t done = 0;
            int error = native_console(server, n == 0 ? LKL_CONSOLE_READ_OUT : LKL_CONSOLE_READ_ERR,
                bytes, sizeof(bytes), 0, &done);
            if (error != 0)
                return error;
            ring_append(server, bytes, done);
            total += done;
        }
        if (total == 0)
            return 0;
        if (monotonic_milliseconds() >= deadline)
            return ETIMEDOUT;
    }
}

void
lkl_console_server_stop(struct lkl_console_server *server,
    struct lkl_console_server_stats *stats)
{
    if (server == NULL)
        return;
    bool threads_stopped = true;
    {
        uint32_t done;
        int error = native_console(server, LKL_CONSOLE_HUP_IN, NULL, 0, 0, &done);
        pthread_mutex_lock(&server->lock);
        if (error != 0 && server->stats.error == 0)
            server->stats.error = error;
        pthread_mutex_unlock(&server->lock);
    }
    atomic_store_explicit(&server->stopping, true, memory_order_release);
    for (size_t index = 0; index < server->listener_count; index++) {
        (void)shutdown(server->listeners[index], SHUT_RDWR);
        close(server->listeners[index]);
        server->listeners[index] = -1;
    }
    pthread_mutex_lock(&server->lock);
    pthread_cond_broadcast(&server->changed);
    pthread_mutex_unlock(&server->lock);
    if (server->thread_started) {
        if (thread_finished(&server->thread_finished))
            pthread_join(server->thread, NULL);
        else
            threads_stopped = false;
    }
    for (size_t index = 0; index < 2; index++) {
        if (!server->sources[index].started)
            continue;
        if (thread_finished(&server->sources[index].finished))
            pthread_join(server->sources[index].thread, NULL);
        else
            threads_stopped = false;
    }
    int drain_error = threads_stopped ? drain_console(server) : ETIMEDOUT;
    pthread_mutex_lock(&server->lock);
    if (drain_error != 0 && server->stats.error == 0)
        server->stats.error = drain_error;
    atomic_store_explicit(&server->sources_drained, true, memory_order_release);
    pthread_cond_broadcast(&server->changed);
    pthread_mutex_unlock(&server->lock);
    for (unsigned elapsed = 0; elapsed < SHUTDOWN_WAIT_MS; elapsed++) {
        pthread_mutex_lock(&server->lock);
        bool viewers_done = server->active_viewers == 0;
        pthread_mutex_unlock(&server->lock);
        if (viewers_done)
            break;
        usleep(1000);
    }
    pthread_mutex_lock(&server->lock);
    if (server->active_viewers != 0) {
        if (server->stats.error == 0)
            server->stats.error = ETIMEDOUT;
        for (unsigned index = 0; index < server->max_viewers; index++)
            if (server->viewers[index].active)
                (void)shutdown(server->viewers[index].descriptor, SHUT_RDWR);
    }
    pthread_mutex_unlock(&server->lock);
    for (unsigned elapsed = 0; elapsed < SHUTDOWN_WAIT_MS; elapsed++) {
        pthread_mutex_lock(&server->lock);
        bool viewers_done = server->active_viewers == 0;
        pthread_mutex_unlock(&server->lock);
        if (viewers_done)
            break;
        usleep(1000);
    }
    pthread_mutex_lock(&server->lock);
    if (server->active_viewers != 0)
        threads_stopped = false;
    if (!threads_stopped && server->stats.error == 0)
        server->stats.error = ETIMEDOUT;
    server->stats.ring_start = server->ring_start;
    server->stats.ring_end = server->ring_end;
    lklfb_sha256_final(&server->output_hash,
        server->stats.output_sha256);
    pthread_mutex_unlock(&server->lock);
    if (server->trace != NULL) {
        char digest[65];
        for (size_t index = 0; index < 32; index++)
            snprintf(digest + index * 2, 3, "%02x",
                server->stats.output_sha256[index]);
        fprintf(server->trace,
            "{\"event\":\"lkl_console_stop\",\"websockets\":%u,"
            "\"input_bytes\":%" PRIu64 ",\"output_bytes\":%" PRIu64 ","
            "\"output_sha256\":\"%s\",\"ring_start\":%" PRIu64 ","
            "\"ring_end\":%" PRIu64 ",\"dropped_slow\":%u,"
            "\"refused\":%u,\"error\":%d}\n",
            server->stats.authenticated_websockets,
            server->stats.input_bytes, server->stats.output_bytes, digest,
            server->stats.ring_start, server->stats.ring_end,
            server->stats.dropped_slow_viewers,
            server->stats.refused_viewers, server->stats.error);
    }
    if (stats != NULL)
        *stats = server->stats;
    if (!threads_stopped)
        return;
    pthread_mutex_destroy(&server->input_lock);
    pthread_cond_destroy(&server->changed);
    pthread_mutex_destroy(&server->lock);
    memset(server->token, 0, sizeof(server->token));
    free(server->ring);
    free(server);
}
