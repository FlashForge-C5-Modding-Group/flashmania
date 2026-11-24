// The game's sound, to a browser. One thread serves the page and takes WebSocket
// connections; another mixes 10 ms at a time while one is open, and sends it as
// 16-bit stereo PCM. Included by Audio.cpp.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <mutex>

namespace C5Audio
{
const int32 DEFAULT_PORT  = 8095;
const int32 MAX_CLIENTS   = 4;
const int32 CHUNK_FRAMES  = AUDIO_FREQUENCY / 100; // 10 ms
const int32 SEND_TIMEOUT_MS = 100;                 // a listener this far behind is dropped
const uint64 LATE_NS      = 100000000ull;          // further behind than this, start again

int32 listenFd = -1;
int32 clients[MAX_CLIENTS];
int32 clientCount;
std::mutex clientLock;
std::atomic<bool> running;
std::thread server, mixer;

const char PAGE[] = R"(<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>Sonic Mania audio</title></head>
<body style="font:18px system-ui,sans-serif;background:#0b2a6b;color:#fff;text-align:center;padding-top:3em">
<h2>Sonic Mania on the Creator 5</h2>
<button id="go" style="font-size:1.4em;padding:.5em 1.2em">Start audio</button>
<p id="state"></p>
<script>
const go = document.getElementById("go"), state = document.getElementById("state");
// frames: aim for 80 ms queued, never more than 300 ms
const RATE = 44100, TARGET = RATE * 0.08, DEADBAND = RATE * 0.01, MAX = RATE * 0.3;
go.onclick = () => {
  go.disabled = true;
  const ctx = new (window.AudioContext || window.webkitAudioContext)({ sampleRate: RATE, latencyHint: "interactive" });
  // queued: frames left from frame idx of queue[0]; frac: position between it and the next
  const queue = []; let idx = 0, frac = 0, queued = 0, playing = false, avg = TARGET;
  // ScriptProcessor, as AudioWorklet needs HTTPS
  const node = ctx.createScriptProcessor(1024, 0, 2);
  node.onaudioprocess = e => {
    const l = e.outputBuffer.getChannelData(0), r = e.outputBuffer.getChannelData(1);
    if (!playing && queued >= TARGET) { playing = true; avg = queued; }
    // Plays up to 2% faster or slower to bring the queue back to TARGET, so a
    // network burst or clock drift doesn't leave the sound behind the picture
    avg += (queued - avg) * 0.05;
    const err = Math.abs(avg - TARGET) < DEADBAND ? 0 : (avg - TARGET) / RATE;
    const step = 1 + Math.max(-0.02, Math.min(0.02, err * 0.5));
    for (let i = 0; i < l.length; i++) {
      if (!playing || queued < 2) { l[i] = r[i] = 0; playing = false; continue; }
      let d = queue[0];
      const n = idx + 1 < d.length / 2 ? d : queue[1], j = n === d ? (idx + 1) * 2 : 0;
      const a = idx * 2;
      l[i] = (d[a] + (n[j] - d[a]) * frac) / 32768;
      r[i] = (d[a + 1] + (n[j + 1] - d[a + 1]) * frac) / 32768;
      frac += step;
      while (frac >= 1) {
        frac -= 1; idx++; queued--;
        if (idx >= d.length / 2) { queue.shift(); idx = 0; d = queue[0]; if (!d) break; }
      }
    }
  };
  node.connect(ctx.destination);
  const connect = () => {
    const ws = new WebSocket("ws://" + location.host + "/audio");
    ws.binaryType = "arraybuffer";
    ws.onopen = () => state.textContent = "Playing";
    ws.onmessage = e => {
      const d = new Int16Array(e.data);
      queue.push(d); queued += d.length / 2;
      while (queued > MAX && queue.length > 2) { queued -= queue[0].length / 2 - idx; queue.shift(); idx = 0; frac = 0; }
    };
    ws.onclose = () => { state.textContent = "Waiting for the game..."; setTimeout(connect, 1000); };
  };
  connect();
};
</script></body></html>)";

// ---- SHA-1 and base64, for the WebSocket handshake

void Sha1(const uint8 *data, size_t len, uint8 out[20])
{
    uint32 h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    size_t total = ((len + 8) / 64 + 1) * 64;
    uint8 *msg   = (uint8 *)calloc(total, 1);
    memcpy(msg, data, len);
    msg[len] = 0x80;
    uint64 bits = (uint64)len * 8;
    for (int32 i = 0; i < 8; ++i) msg[total - 1 - i] = (uint8)(bits >> (8 * i));
    for (size_t chunk = 0; chunk < total; chunk += 64) {
        uint32 w[80];
        for (int32 i = 0; i < 16; ++i)
            w[i] = (uint32)msg[chunk + 4 * i] << 24 | msg[chunk + 4 * i + 1] << 16 | msg[chunk + 4 * i + 2] << 8 | msg[chunk + 4 * i + 3];
        for (int32 i = 16; i < 80; ++i) {
            uint32 v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
            w[i]     = v << 1 | v >> 31;
        }
        uint32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int32 i = 0; i < 80; ++i) {
            uint32 f, k;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999;
            }
            else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            }
            else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            }
            else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            uint32 t = (a << 5 | a >> 27) + f + e + k + w[i];
            e        = d;
            d        = c;
            c        = b << 30 | b >> 2;
            b        = a;
            a        = t;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    free(msg);
    for (int32 i = 0; i < 20; ++i) out[i] = (uint8)(h[i / 4] >> (24 - 8 * (i % 4)));
}

void Base64(const uint8 *in, size_t len, char *out)
{
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32 v = in[i] << 16 | (i + 1 < len ? in[i + 1] << 8 : 0) | (i + 2 < len ? in[i + 2] : 0);
        out[o++] = abc[v >> 18 & 63];
        out[o++] = abc[v >> 12 & 63];
        out[o++] = i + 1 < len ? abc[v >> 6 & 63] : '=';
        out[o++] = i + 2 < len ? abc[v & 63] : '=';
    }
    out[o] = 0;
}

bool SendAll(int32 fd, const void *data, size_t len)
{
    const uint8 *p = (const uint8 *)data;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0)
            return false;
        p += n;
        len -= n;
    }
    return true;
}

// "/" gets the page; "/audio" with a WebSocket key becomes a listener
void Answer(int32 fd)
{
    char req[4096];
    int32 got = 0;
    struct pollfd p = { fd, POLLIN, 0 };
    while (got < (int32)sizeof(req) - 1 && poll(&p, 1, 2000) > 0) {
        ssize_t n = recv(fd, req + got, sizeof(req) - 1 - got, 0);
        if (n <= 0)
            break;
        got += n;
        req[got] = 0;
        if (strstr(req, "\r\n\r\n"))
            break;
    }
    req[got] = 0;
    const char *key = strcasestr(req, "Sec-WebSocket-Key:");
    if (!strncmp(req, "GET /audio", 10) && key) {
        key += strlen("Sec-WebSocket-Key:");
        while (*key == ' ') ++key;
        char joined[128];
        int32 n = 0;
        while (key[n] && key[n] != '\r' && n < 60) ++n;
        snprintf(joined, sizeof(joined), "%.*s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", n, key);
        uint8 digest[20];
        char accept[32];
        Sha1((const uint8 *)joined, strlen(joined), digest);
        Base64(digest, 20, accept);
        char reply[256];
        snprintf(reply, sizeof(reply),
                 "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", accept);
        std::lock_guard<std::mutex> guard(clientLock);
        if (clientCount < MAX_CLIENTS && SendAll(fd, reply, strlen(reply))) {
            int32 one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            struct timeval tv = { 0, SEND_TIMEOUT_MS * 1000 };
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            clients[clientCount++] = fd;
            RSDK::PrintLog(RSDK::PRINT_NORMAL, "C5: audio listener connected");
            return;
        }
    }
    else {
        char head[160];
        snprintf(head, sizeof(head), "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %d\r\nConnection: close\r\n\r\n",
                 (int)strlen(PAGE));
        SendAll(fd, head, strlen(head)) && SendAll(fd, PAGE, strlen(PAGE));
    }
    close(fd);
}

void DropClient(int32 i)
{
    close(clients[i]);
    clients[i] = clients[--clientCount];
    RSDK::PrintLog(RSDK::PRINT_NORMAL, "C5: audio listener left");
}

void Serve()
{
    while (running) {
        struct pollfd fds[1 + MAX_CLIENTS];
        int32 count = 0;
        fds[count++] = { listenFd, POLLIN, 0 };
        {
            std::lock_guard<std::mutex> guard(clientLock);
            for (int32 i = 0; i < clientCount; ++i) fds[count++] = { clients[i], POLLIN, 0 };
        }
        if (poll(fds, count, 200) <= 0)
            continue;
        if (fds[0].revents & POLLIN) {
            int32 fd = accept(listenFd, NULL, NULL);
            if (fd >= 0)
                Answer(fd);
        }
        // a listener only ever sends pings or a close: anything else read is dropped
        std::lock_guard<std::mutex> guard(clientLock);
        for (int32 f = 1; f < count; ++f) {
            if (!fds[f].revents)
                continue;
            for (int32 i = 0; i < clientCount; ++i) {
                if (clients[i] != fds[f].fd)
                    continue;
                uint8 junk[512];
                ssize_t n = recv(clients[i], junk, sizeof(junk), MSG_DONTWAIT);
                if (n == 0 || (n < 0 && errno != EAGAIN) || (n > 0 && (junk[0] & 0x0F) == 0x8))
                    DropClient(i);
                break;
            }
        }
    }
}

uint64 NowNs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

void Mix()
{
    static SAMPLE_FORMAT mixed[CHUNK_FRAMES * AUDIO_CHANNELS];
    static uint8 frame[4 + CHUNK_FRAMES * AUDIO_CHANNELS * 2];
    const int32 payload = CHUNK_FRAMES * AUDIO_CHANNELS * 2;
    frame[0] = 0x82; // final, binary
    frame[1] = 126;  // 16-bit length follows
    frame[2] = (uint8)(payload >> 8);
    frame[3] = (uint8)payload;
    int16 *pcm = (int16 *)(frame + 4);
    uint64 next = 0;
    // mania.sh starts the game at nice 10, below Klipper; sound goes ahead of the
    // game's drawing, so a busy frame doesn't cut it up
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 0);
    const bool bench = getenv("C5_BENCH") != NULL;
    uint64 mixTotal = 0, mixWorst = 0;
    int32 mixCount = 0, late = 0;
    while (running) {
        int32 listening;
        {
            std::lock_guard<std::mutex> guard(clientLock);
            listening = clientCount;
        }
        if (!listening) { // nothing mixed, so music holds its place
            usleep(50000);
            next = 0;
            continue;
        }
        uint64 now = NowNs();
        if (next && now > next + LATE_NS)
            late++;
        if (!next || now > next + LATE_NS)
            next = now;
        if (now < next) {
            uint64 left        = next - now;
            struct timespec ts = { 0, (long)left };
            nanosleep(&ts, NULL);
        }
        next += 10000000ull;

        uint64 mixStart = bench ? NowNs() : 0;
        RSDK::AudioDevice::ProcessAudioMixing(mixed, CHUNK_FRAMES * AUDIO_CHANNELS);
        if (bench) {
            uint64 took = NowNs() - mixStart;
            mixTotal += took;
            if (took > mixWorst)
                mixWorst = took;
            if (++mixCount == 500) { // 5 s
                fprintf(stderr, "C5: audio: %.2f ms to mix 10 ms, worst %.2f ms, fell behind %d times\n", mixTotal / 1e6 / mixCount,
                        mixWorst / 1e6, late);
                mixTotal = mixWorst = 0;
                mixCount = late = 0;
            }
        }
        for (int32 i = 0; i < CHUNK_FRAMES * AUDIO_CHANNELS; ++i) {
            float v = mixed[i] * 32767.0f;
            pcm[i]  = (int16)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v);
        }
        std::lock_guard<std::mutex> guard(clientLock);
        for (int32 i = 0; i < clientCount; ++i)
            if (!SendAll(clients[i], frame, sizeof(frame)))
                DropClient(i--);
    }
}
} // namespace C5Audio

uint8 AudioDevice::contextInitialized;

bool32 AudioDevice::Init()
{
    if (!contextInitialized) {
        contextInitialized = true;
        InitAudioChannels();
    }
    const char *env = getenv("C5_AUDIO_PORT");
    int32 port      = env ? atoi(env) : C5Audio::DEFAULT_PORT;
    if (port <= 0 || C5Audio::running)
        return true; // C5_AUDIO_PORT=0: silent

    int32 fd = socket(AF_INET, SOCK_STREAM, 0);
    int32 one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons((uint16)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, 4)) {
        PrintLog(PRINT_NORMAL, "C5: no audio: can't listen on port %d", port);
        if (fd >= 0)
            close(fd);
        return true; // the game still runs, silent
    }
    C5Audio::listenFd = fd;
    C5Audio::running  = true;
    C5Audio::server   = std::thread(C5Audio::Serve);
    C5Audio::mixer    = std::thread(C5Audio::Mix);
    PrintLog(PRINT_NORMAL, "C5: audio on port %d", port);
    return true;
}

void AudioDevice::Release()
{
    if (!C5Audio::running)
        return;
    C5Audio::running = false;
    if (C5Audio::mixer.joinable())
        C5Audio::mixer.join();
    if (C5Audio::server.joinable())
        C5Audio::server.join();
    for (int32 i = 0; i < C5Audio::clientCount; ++i) close(C5Audio::clients[i]);
    C5Audio::clientCount = 0;
    close(C5Audio::listenFd);
    C5Audio::listenFd = -1;
}

void AudioDevice::InitAudioChannels() { AudioDeviceBase::InitAudioChannels(); }
