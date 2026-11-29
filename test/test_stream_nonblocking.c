/*
  Integration tests for non-blocking stream socket sending.

  These exercise the public write/drain contract between
  NET_WriteToStreamSocket(), NET_GetStreamSocketPendingWrites() and
  NET_WaitUntilStreamSocketDrained() over a real loopback TCP connection:

  1. The backlog a sender reports must stay consistent with the ordered
     stream the game side eventually receives, including while bytes have
     been handed to the operating system but not yet consumed by the peer.
  2. On the way out, a drained local queue (zero pending bytes, the socket
     still accepting writes) must be distinguishable from a dead connection
     (writes fail, and any pump of abandoned buffered bytes reports -1), since
     the two say different things about uncommitted input.

  The peer side of each connection runs in an SDL thread and talks through
  the public SDL_net API as well, so the library is only used as documented.
*/

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3_net/SDL_net.h>

/*
 * A game frame is a fixed-size, self-describing record: a sequence number
 * followed by a payload whose contents derive from that sequence, so the
 * receiving side can prove both completeness and ordering.
 */
#define FRAME_SIZE          64
#define FRAME_HEADER_BYTES  (int) sizeof (Uint32)
#define FRAME_PAYLOAD_BYTES (FRAME_SIZE - FRAME_HEADER_BYTES)

/* Frames exchanged in the ordered-delivery portion of each test. */
#define TOTAL_FRAMES        4096

/*
 * Backpressure fill frames live in their own sequence range, so they can be
 * distinguished from the verifiable game stream that follows them.
 */
#define FILL_FRAME_BASE     0x40000000u

/*
 * Upper bound while filling the socket under backpressure. The loop stops as
 * soon as a library-level backlog actually forms, so this only has to exceed
 * the largest plausible loopback socket buffer, not match a specific OS.
 */
#define BACKLOG_FILL_FRAMES 16384

/*
 * How long to wait for a peer reset to surface. Some platforms only report a
 * closed connection after a retransmission timeout, so keep this generous.
 */
#define FAILURE_WAIT_MS     30000

#define TEST_BASE_PORT      34121
#define TEST_PORT_SPAN      32

#define WAIT_LIMIT_MS       15000

static int tests_run;
static int tests_failed;
static int checks_failed;

#define TEST_CHECK(condition, ...)                                                                     \
    do {                                                                                               \
        if (!(condition)) {                                                                            \
            SDL_LogError(SDL_LOG_CATEGORY_TEST, "  FAIL (%s:%d): ", __FILE__, __LINE__);               \
            SDL_LogError(SDL_LOG_CATEGORY_TEST, __VA_ARGS__);                                          \
            checks_failed++;                                                                           \
        }                                                                                              \
    } while (0)

#define RUN_TEST(call)                                                                                 \
    do {                                                                                               \
        SDL_Log("---- %s", #call);                                                                     \
        const int before = checks_failed;                                                              \
        tests_run++;                                                                                   \
        call;                                                                                          \
        if (checks_failed != before) {                                                                 \
            tests_failed++;                                                                            \
        }                                                                                              \
    } while (0)

static void StoreU32LE(Uint8 *out, Uint32 value)
{
    out[0] = (Uint8) (value & 0xFFu);
    out[1] = (Uint8) ((value >> 8) & 0xFFu);
    out[2] = (Uint8) ((value >> 16) & 0xFFu);
    out[3] = (Uint8) ((value >> 24) & 0xFFu);
}

static Uint32 LoadU32LE(const Uint8 *in)
{
    return ((Uint32) in[0]) |
           ((Uint32) in[1] << 8) |
           ((Uint32) in[2] << 16) |
           ((Uint32) in[3] << 24);
}

static void EncodeFrame(Uint8 frame[FRAME_SIZE], Uint32 sequence)
{
    StoreU32LE(frame, sequence);
    for (int i = 0; i < FRAME_PAYLOAD_BYTES; i++) {
        frame[FRAME_HEADER_BYTES + i] = (Uint8) ((sequence * 31u + (Uint32) i) & 0xFFu);
    }
}

static bool VerifyFrame(const Uint8 frame[FRAME_SIZE], Uint32 sequence)
{
    if (LoadU32LE(frame) != sequence) {
        return false;
    }
    for (int i = 0; i < FRAME_PAYLOAD_BYTES; i++) {
        const Uint8 expected = (Uint8) ((sequence * 31u + (Uint32) i) & 0xFFu);
        if (frame[FRAME_HEADER_BYTES + i] != expected) {
            return false;
        }
    }
    return true;
}

/* How the peer thread treats an accepted connection. */
typedef enum PeerMode
{
    PEER_DRAIN,   /* read everything, checking every frame, until the connection drops */
    PEER_HOLD,    /* accept but do not read until released, then drain and verify */
    PEER_CLOSE    /* accept and immediately disconnect, so writes fail on the other side */
} PeerMode;

typedef struct PeerContext
{
    PeerMode mode;
    Uint16 port;
    Uint32 expected_frames;   /* frames a draining peer must reassemble */
    SDL_Semaphore *ready;       /* signalled once the server is listening */
    SDL_Semaphore *release;     /* PEER_HOLD waits on this before reading */
    SDL_Semaphore *closed;      /* PEER_CLOSE signals this after disconnecting */
    SDL_Semaphore *finished;    /* signalled once a draining peer has fully wound down */
    SDL_AtomicInt frames_seen;  /* complete, verified frames consumed */
    bool failed;
} PeerContext;

static int PeerThreadMain(void *userdata)
{
    PeerContext *ctx = (PeerContext *) userdata;
    NET_Server *server = NET_CreateServer(NULL, ctx->port, 0);
    if (!server) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST, "  peer: NET_CreateServer failed: %s", SDL_GetError());
        ctx->failed = true;
        SDL_SignalSemaphore(ctx->ready);
        return 0;
    }
    SDL_SignalSemaphore(ctx->ready);

    NET_StreamSocket *conn = NULL;
    const Uint64 deadline = SDL_GetTicks() + WAIT_LIMIT_MS;
    while (!conn && SDL_GetTicks() < deadline) {
        if (!NET_AcceptClient(server, &conn)) {
            SDL_LogError(SDL_LOG_CATEGORY_TEST, "  peer: NET_AcceptClient failed: %s", SDL_GetError());
            ctx->failed = true;
            goto done;
        }
        if (!conn) {
            SDL_Delay(5);
        }
    }
    if (!conn) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST, "  peer: timed out waiting for a connection");
        ctx->failed = true;
        goto done;
    }

    if (ctx->mode == PEER_CLOSE) {
        NET_DestroyStreamSocket(conn);
        SDL_SignalSemaphore(ctx->closed);
        goto done;
    }

    if (ctx->mode == PEER_HOLD) {
        if (!SDL_WaitSemaphoreTimeout(ctx->release, WAIT_LIMIT_MS)) {
            SDL_LogError(SDL_LOG_CATEGORY_TEST, "  peer: timed out waiting to be released");
            ctx->failed = true;
            NET_DestroyStreamSocket(conn);
            SDL_SignalSemaphore(ctx->finished);
            goto done;
        }
    }

    Uint8 assembly[FRAME_SIZE];
    int assembly_len = 0;
    Uint32 expected = 0;
    for (;;) {
        Uint8 chunk[256];
        const int br = NET_ReadFromStreamSocket(conn, chunk, sizeof (chunk));
        if (br < 0) {
            break;  /* the client disconnected after a clean shutdown */
        } else if (br == 0) {
            SDL_Delay(2);
            continue;
        }

        for (int i = 0; i < br; i++) {
            assembly[assembly_len++] = chunk[i];
            if (assembly_len == FRAME_SIZE) {
                const Uint32 sequence = LoadU32LE(assembly);
                if (sequence >= FILL_FRAME_BASE) {
                    if (!VerifyFrame(assembly, sequence)) {
                        SDL_LogError(SDL_LOG_CATEGORY_TEST, "  peer: fill frame %u corrupt", sequence);
                        ctx->failed = true;
                        NET_DestroyStreamSocket(conn);
                        SDL_SignalSemaphore(ctx->finished);
                        goto done;
                    }
                } else {
                    if (!VerifyFrame(assembly, expected)) {
                        SDL_LogError(SDL_LOG_CATEGORY_TEST, "  peer: frame %u corrupt or out of order (got %u)", expected, sequence);
                        ctx->failed = true;
                        NET_DestroyStreamSocket(conn);
                        SDL_SignalSemaphore(ctx->finished);
                        goto done;
                    }
                    expected++;
                    SDL_SetAtomicInt(&ctx->frames_seen, (int) expected);
                }
                assembly_len = 0;
            }
        }
    }

    if (assembly_len != 0 || expected != ctx->expected_frames) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST, "  peer: ended with %u of %u frames and %d stray bytes",
                     expected, ctx->expected_frames, assembly_len);
        ctx->failed = true;
    }
    NET_DestroyStreamSocket(conn);
    SDL_SignalSemaphore(ctx->finished);

done:
    NET_DestroyServer(server);
    return 0;
}

/* Bring up a listening peer and connect a client socket to it. */
static NET_StreamSocket *ConnectPeer(PeerContext *ctx, Uint16 port, PeerMode mode)
{
    ctx->mode = mode;
    ctx->port = port;
    ctx->expected_frames = TOTAL_FRAMES;
    ctx->ready = SDL_CreateSemaphore(0);
    ctx->release = SDL_CreateSemaphore(0);
    ctx->closed = SDL_CreateSemaphore(0);
    ctx->finished = SDL_CreateSemaphore(0);
    SDL_SetAtomicInt(&ctx->frames_seen, 0);
    ctx->failed = false;

    SDL_Thread *thread = SDL_CreateThread(PeerThreadMain, "sdl-net-test-peer", ctx);
    if (!thread) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST, "  SDL_CreateThread failed: %s", SDL_GetError());
        return NULL;
    }
    SDL_DetachThread(thread);

    if (!SDL_WaitSemaphoreTimeout(ctx->ready, WAIT_LIMIT_MS)) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST, "  peer server never became ready");
        return NULL;
    } else if (ctx->failed) {
        return NULL;
    }

    NET_Address *loopback = NET_ResolveHostname("127.0.0.1");
    if (!loopback || NET_WaitUntilResolved(loopback, WAIT_LIMIT_MS) != NET_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST, "  failed to resolve loopback: %s", SDL_GetError());
        if (loopback) {
            NET_UnrefAddress(loopback);
        }
        return NULL;
    }

    NET_StreamSocket *client = NULL;
    const Uint64 deadline = SDL_GetTicks() + WAIT_LIMIT_MS;
    while (!client && SDL_GetTicks() < deadline) {
        client = NET_CreateClient(loopback, port, 0);
        if (client && NET_WaitUntilConnected(client, 100) == NET_SUCCESS) {
            break;
        }
        if (client) {
            NET_DestroyStreamSocket(client);
            client = NULL;
        }
        SDL_Delay(5);
    }
    NET_UnrefAddress(loopback);

    if (!client) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST, "  failed to connect to peer on port %u", (unsigned) port);
    }
    return client;
}

static void DestroyPeer(PeerContext *ctx)
{
    if (ctx->finished) {
        SDL_DestroySemaphore(ctx->finished);
    }
    if (ctx->closed) {
        SDL_DestroySemaphore(ctx->closed);
    }
    if (ctx->release) {
        SDL_DestroySemaphore(ctx->release);
    }
    if (ctx->ready) {
        SDL_DestroySemaphore(ctx->ready);
    }
}

/* Send every frame through the non-blocking write path, one frame at a time. */
static bool SendAllFrames(NET_StreamSocket *sock)
{
    Uint8 frame[FRAME_SIZE];
    for (Uint32 i = 0; i < TOTAL_FRAMES; i++) {
        EncodeFrame(frame, i);
        if (!NET_WriteToStreamSocket(sock, frame, FRAME_SIZE)) {
            SDL_LogError(SDL_LOG_CATEGORY_TEST, "  NET_WriteToStreamSocket failed at frame %u: %s", i, SDL_GetError());
            return false;
        }
    }
    return true;
}

static void TestBacklogAccountingAndOrderedDelivery(Uint16 port)
{
    PeerContext peer;
    SDL_zerop(&peer);
    peer.expected_frames = TOTAL_FRAMES;
    NET_StreamSocket *client = ConnectPeer(&peer, port, PEER_HOLD);
    TEST_CHECK(client != NULL, "could not establish backlog test connection");
    if (!client) {
        DestroyPeer(&peer);
        return;
    }

    /*
     * Phase 1: the peer is not reading, so feed frames until the kernel
     * buffers fill and the library itself starts holding bytes. Stopping on
     * the first non-zero backlog keeps this independent of any platform
     * buffer size; no write may block or fail while the connection is alive.
     */
    Uint8 frame[FRAME_SIZE];
    Uint32 fill_frames = 0;
    int backlog = 0;
    const Uint64 write_start = SDL_GetTicks();
    for (Uint32 i = 0; i < BACKLOG_FILL_FRAMES; i++) {
        EncodeFrame(frame, FILL_FRAME_BASE + i);
        TEST_CHECK(NET_WriteToStreamSocket(client, frame, FRAME_SIZE), "backlog write %u failed: %s", i, SDL_GetError());
        fill_frames++;
        backlog = NET_GetStreamSocketPendingWrites(client);
        TEST_CHECK(backlog >= 0, "pending writes reported failure while connected: %s", SDL_GetError());
        if (backlog > 0) {
            break;
        }
    }
    const Uint64 write_ticks = SDL_GetTicks() - write_start;
    TEST_CHECK(write_ticks < (Uint64) WAIT_LIMIT_MS, "filling the backlog blocked for %llu ms", (unsigned long long) write_ticks);

    /*
     * Combined with the bound below, a non-zero value proves pending only
     * counts library-buffered bytes: the kernel already accepted the rest
     * without the peer reading a single frame.
     */
    TEST_CHECK(backlog > 0, "never formed a library backlog within %u frames", (unsigned) BACKLOG_FILL_FRAMES);
    TEST_CHECK(backlog <= (int) (fill_frames * FRAME_SIZE), "backlog %d exceeds %u bytes ever queued",
               backlog, (unsigned) (fill_frames * FRAME_SIZE));
    TEST_CHECK(backlog % FRAME_SIZE == 0, "backlog %d is not whole frames", backlog);
    TEST_CHECK(SDL_GetAtomicInt(&peer.frames_seen) == 0, "peer consumed data while holding the connection");

    /*
     * A zero-timeout drain is a plain status query: it must report the queued
     * bytes without blocking, and must never misreport this healthy socket as
     * failed. (A timed wait may legitimately move some queued bytes into the
     * kernel, so its remaining count is platform-dependent and not asserted.)
     */
    const int probed = NET_WaitUntilStreamSocketDrained(client, 0);
    const int pending_now = NET_GetStreamSocketPendingWrites(client);
    TEST_CHECK(probed >= 0, "zero-timeout drain reported failure on a healthy connection: %s", SDL_GetError());
    TEST_CHECK(probed == pending_now,
               "zero-timeout drain (%d) disagrees with pending writes (%d)", probed, pending_now);

    /*
     * Phase 2: release the peer and send the ordered game stream using frame
     * sequence numbers the verifier expects, independent of how many frames
     * phase 1 used to build backpressure.
     */
    SDL_SignalSemaphore(peer.release);

    Uint32 frames_sent = 0;
    for (Uint32 i = 0; i < TOTAL_FRAMES; i++) {
        EncodeFrame(frame, i);
        if (!NET_WriteToStreamSocket(client, frame, FRAME_SIZE)) {
            SDL_LogError(SDL_LOG_CATEGORY_TEST, "  NET_WriteToStreamSocket failed at frame %u: %s", i, SDL_GetError());
            TEST_CHECK(false, "could not send the full frame stream");
            break;
        }
        frames_sent++;
    }
    TEST_CHECK(frames_sent == TOTAL_FRAMES, "sender only queued %u of %d frames", frames_sent, TOTAL_FRAMES);

    /*
     * Once the library queue is empty every frame has been accepted by the
     * operating system, even though the peer may not have read it yet:
     * zero pending is a local-buffer statement, not a delivery statement.
     */
    const int drained = NET_WaitUntilStreamSocketDrained(client, WAIT_LIMIT_MS);
    TEST_CHECK(drained == 0, "drain returned %d instead of 0: %s", drained, SDL_GetError());
    TEST_CHECK(NET_GetStreamSocketPendingWrites(client) == 0, "pending writes disagrees with a completed drain");

    const Uint64 deadline = SDL_GetTicks() + WAIT_LIMIT_MS;
    while (SDL_GetAtomicInt(&peer.frames_seen) < (int) TOTAL_FRAMES && SDL_GetTicks() < deadline) {
        SDL_Delay(5);
    }
    TEST_CHECK(SDL_GetAtomicInt(&peer.frames_seen) == TOTAL_FRAMES,
               "peer received %d of %d frames in order", SDL_GetAtomicInt(&peer.frames_seen), TOTAL_FRAMES);
    TEST_CHECK(!peer.failed, "peer observed corrupt or reordered data");

    NET_DestroyStreamSocket(client);
    TEST_CHECK(SDL_WaitSemaphoreTimeout(peer.finished, WAIT_LIMIT_MS),
               "backlog peer did not wind down after shutdown");
    DestroyPeer(&peer);
}

static void TestDrainDistinguishesHealthyFromDead(Uint16 port)
{
    /*
     * Healthy path: a peer that drains everything lets the local queue empty
     * to zero, and the socket remains usable afterwards. The zero means "all
     * queued input has been handed off", so it is safe to leave cleanly.
     */
    PeerContext healthy;
    SDL_zerop(&healthy);
    NET_StreamSocket *alive = ConnectPeer(&healthy, port, PEER_DRAIN);
    healthy.expected_frames = TOTAL_FRAMES + 1;  /* includes the post-drain probe below */
    TEST_CHECK(alive != NULL, "could not establish healthy drain connection");
    if (alive) {
        TEST_CHECK(SendAllFrames(alive), "write failed on the healthy connection");
        const int drained = NET_WaitUntilStreamSocketDrained(alive, WAIT_LIMIT_MS);
        TEST_CHECK(drained == 0, "healthy socket drain returned %d: %s", drained, SDL_GetError());
        TEST_CHECK(NET_GetStreamSocketPendingWrites(alive) == 0, "healthy socket still reports a backlog");

        Uint8 probe[FRAME_SIZE];
        EncodeFrame(probe, TOTAL_FRAMES);
        TEST_CHECK(NET_WriteToStreamSocket(alive, probe, FRAME_SIZE),
                   "healthy socket rejected a write after draining: %s", SDL_GetError());
        TEST_CHECK(NET_WaitUntilStreamSocketDrained(alive, WAIT_LIMIT_MS) == 0,
                   "post-drain write could not be flushed");

        /*
         * Let the peer consume every frame (including the probe) and wind its
         * read loop down before closing the socket, so its EOF lands after the
         * final frame rather than racing the last read.
         */
        const Uint64 flush_deadline = SDL_GetTicks() + WAIT_LIMIT_MS * 2;
        while (SDL_GetAtomicInt(&healthy.frames_seen) < (int) healthy.expected_frames && SDL_GetTicks() < flush_deadline) {
            SDL_Delay(2);
        }
        NET_DestroyStreamSocket(alive);
        TEST_CHECK(SDL_WaitSemaphoreTimeout(healthy.finished, WAIT_LIMIT_MS),
                   "healthy peer did not wind down after shutdown");
    }
    TEST_CHECK(SDL_GetAtomicInt(&healthy.frames_seen) == (int) healthy.expected_frames,
               "healthy peer got %d of %u frames", SDL_GetAtomicInt(&healthy.frames_seen), healthy.expected_frames);
    TEST_CHECK(!healthy.failed, "healthy peer reported a stream error");
    DestroyPeer(&healthy);

    /*
     * Dead path: the peer disconnects without reading. Once the local stack
     * notices, NET_WriteToStreamSocket must fail; from that point the socket is
     * unusable. That explicit, persistent write failure is what distinguishes
     * a dead connection from a healthy one whose queue merely drained to zero.
     *
     * The pending/drain queries only fail (-1) when they have to pump a
     * library-buffered byte through the dead handle. With nothing buffered, an
     * empty queue correctly reports zero, so the write result is the only
     * reliable tripwire here and is what this asserts.
     */
    PeerContext dead;
    SDL_zerop(&dead);
    NET_StreamSocket *gone = ConnectPeer(&dead, (Uint16) (port + 1), PEER_CLOSE);
    dead.expected_frames = 0;
    TEST_CHECK(gone != NULL, "could not establish closing connection");
    if (gone) {
        TEST_CHECK(SDL_WaitSemaphoreTimeout(dead.closed, WAIT_LIMIT_MS),
                   "peer never confirmed the disconnect");

        Uint8 frame[FRAME_SIZE];
        EncodeFrame(frame, 0);

        bool write_ok = true;
        const Uint64 deadline = SDL_GetTicks() + FAILURE_WAIT_MS;
        while (SDL_GetTicks() < deadline) {
            write_ok = NET_WriteToStreamSocket(gone, frame, FRAME_SIZE);
            if (!write_ok) {
                break;
            }
            SDL_Delay(5);
        }
        TEST_CHECK(!write_ok, "writes kept succeeding after the peer disconnected");

        /* The socket is dead now; every subsequent write must keep failing. */
        TEST_CHECK(!NET_WriteToStreamSocket(gone, frame, FRAME_SIZE),
                   "a dead socket accepted another write after failing");

        /*
         * Whatever the pending query returns here (zero for an empty queue, or
         * -1 if buffered bytes were abandoned), it must be self-consistent:
         * the drain wait reports the same value, and the connection cannot be
         * revived by further writes.
         */
        const int pending = NET_GetStreamSocketPendingWrites(gone);
        const int drained = NET_WaitUntilStreamSocketDrained(gone, FAILURE_WAIT_MS);
        TEST_CHECK(pending == drained,
                   "pending (%d) and drain (%d) disagree on the dead socket", pending, drained);
        TEST_CHECK(pending <= 0, "a dead socket reported %d pending bytes", pending);

        NET_DestroyStreamSocket(gone);
    }
    DestroyPeer(&dead);
}

int main(int argc, char *argv[])
{
    (void) argc;
    (void) argv;

    if (!SDL_Init(0)) {
        SDL_Log("SDL_Init(0) failed: %s", SDL_GetError());
        return 1;
    }
    if (!NET_Init()) {
        SDL_Log("NET_Init failed: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    /*
     * Find two consecutive free loopback ports up front; the backlog test and
     * the teardown test each own a connection tree on base and base+1.
     */
    Uint16 base_port = 0;
    for (Uint16 candidate = TEST_BASE_PORT; candidate + 1 < TEST_BASE_PORT + TEST_PORT_SPAN; candidate++) {
        NET_Server *probes[2];
        bool all_free = true;
        for (int i = 0; i < 2; i++) {
            probes[i] = NET_CreateServer(NULL, (Uint16) (candidate + i), 0);
            if (!probes[i]) {
                all_free = false;
            }
        }
        for (int i = 0; i < 2; i++) {
            if (probes[i]) {
                NET_DestroyServer(probes[i]);
            }
        }
        if (all_free) {
            base_port = candidate;
            break;
        }
    }
    if (base_port == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST, "could not find two free consecutive loopback ports in the test range");
        NET_Quit();
        SDL_Quit();
        return 1;
    }

    RUN_TEST(TestBacklogAccountingAndOrderedDelivery(base_port));
    RUN_TEST(TestDrainDistinguishesHealthyFromDead((Uint16) (base_port + 1)));

    NET_Quit();
    SDL_Quit();

    if (checks_failed) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST, "%d of %d tests failed (%d failed checks)", tests_failed, tests_run, checks_failed);
        return 1;
    }
    SDL_Log("All %d tests passed", tests_run);
    return 0;
}
