/*
 * This example manages a player's request to take a seat in a networked
 * game room, built on top of SDL_net's asynchronous stream sockets.
 *
 * A seat request is the whole attempt to get into a room. The underlying
 * TCP connection negotiates asynchronously ("handshake"), and the game keeps
 * running its main loop while it does. The request follows four rules:
 *
 *   1. A request produces at most one final seat result. Polling it again
 *      after it finished hands back the same result, never a second one.
 *      SeatRequest_Reset() is what moves back to the idle state.
 *   2. Each Poll() only waits a short slice, so the loop stays responsive.
 *      A slice that times out is not a failure: the next loop keeps waiting,
 *      until the whole request reaches its entry deadline.
 *   3. The request ends only when the player explicitly cancels it, the
 *      entry deadline passes, or the connection reaches a final state.
 *   4. Reissuing a request abandons the old in-flight connection and waits
 *      only on a brand new socket, so a late result from the old connection
 *      can never satisfy the new request.
 *
 * Run with a server address to see the interactive demo (J join, C cancel,
 * Q quit). Run with --selftest for a headless check of the rules above.
 *
 * This is demonstration code; don't use it as-is for anything serious!
 */

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3_net/SDL_net.h>

/* How long one Poll() may block. Bounding this keeps the main loop ticking
   so input (like the cancel key) is noticed instead of blocking forever. */
#define SEAT_POLL_TIMEOUT_MS 100

/* Default cap on the whole entry attempt. Only this deadline, not a single
   poll timeout, can end the request as a timeout. */
#define SEAT_ENTRY_TIMEOUT_MS 8000

/* What a seat request is currently telling the caller. */
typedef enum SeatEvent
{
    SEAT_IDLE,     /* no request is in flight (only ever reported when idle). */
    SEAT_PENDING,  /* handshake in progress; poll again on the next loop. */
    SEAT_CONNECTED, /* final: the seat is yours; claim its socket with TakeSeat(). */
    SEAT_FAILED,   /* final: the connection could not be made. */
    SEAT_CANCELLED, /* final: the player backed out during the handshake. */
    SEAT_TIMED_OUT  /* final: the whole entry deadline elapsed. */
} SeatEvent;

/*
 * One in-flight entry request. Initialize with SDL_zero(), then call
 * SeatRequest_Reissue() to start. All access stays on the main thread.
 *
 * A zeroed/reset request has sock == NULL. While a request is in flight that
 * pointer is the only connection the request accepts results from.
 */
typedef struct SeatRequest
{
    NET_StreamSocket *sock;      /* in-flight connection this request waits on. */
    NET_StreamSocket *seat;      /* connected socket, held until TakeSeat() claims it. */
    Uint64 deadline;             /* SDL_GetTicks() value that ends the request. */
    bool finished;               /* true once a final result was produced. */
    SeatEvent result;            /* the sticky final result, until Reset(). */
} SeatRequest;

/* Stop tracking the in-flight connection without producing a result. The
   socket is destroyed; shutting it down does not block the main thread. */
static void SeatRequest_AbandonSocket(SeatRequest *req)
{
    if (req->sock) {
        NET_DestroyStreamSocket(req->sock);
        req->sock = NULL;
    }
}

/* Destroy any connection still owned by the request (in-flight or a seat the
   caller never claimed). */
static void SeatRequest_DestroyOwned(SeatRequest *req)
{
    SeatRequest_AbandonSocket(req);
    if (req->seat) {
        NET_DestroyStreamSocket(req->seat);
        req->seat = NULL;
    }
}

/* True when no request is in flight and no result is waiting to be read. */
static bool SeatRequest_IsIdle(const SeatRequest *req)
{
    return (req->sock == NULL) && (req->seat == NULL) && !req->finished;
}

/*
 * Begin a fresh entry request, replacing anything already in flight.
 *
 * The old connection (if any) is torn down first and can never deliver a
 * result for this request: only the newly created socket is tracked. This is
 * safe to call from any state, including to retry after a final result.
 */
static bool SeatRequest_Reissue(SeatRequest *req, NET_Address *addr, Uint16 port, Uint32 entry_timeout_ms)
{
    SeatRequest_DestroyOwned(req);
    req->finished = false;
    req->result = SEAT_IDLE;
    req->deadline = SDL_GetTicks() + entry_timeout_ms;
    req->sock = NET_CreateClient(addr, port, 0);
    if (!req->sock) {
        /* Even a failure to create the socket is the one final result. */
        req->finished = true;
        req->result = SEAT_FAILED;
        return false;
    }
    return true;
}

/*
 * Advance the request by one main-loop step. Returns the current event:
 * SEAT_PENDING means "call me again later", anything else is the answer.
 *
 * A final result is reported exactly once per request and stays reported on
 * every later Poll() until SeatRequest_Reset() clears it.
 */
static SeatEvent SeatRequest_Poll(SeatRequest *req)
{
    if (req->finished) {
        return req->result;  /* sticky: never produce a second final result. */
    }
    if (req->sock == NULL) {
        return SEAT_IDLE;
    }

    /* The whole-entry deadline is checked before waiting, so an expired
       request ends as a timeout even if a short poll slice would still fit. */
    const Uint64 now = SDL_GetTicks();
    if ((int) (req->deadline - now) <= 0) {
        SeatRequest_AbandonSocket(req);
        req->finished = true;
        req->result = SEAT_TIMED_OUT;
        return req->result;
    }

    /* Bounded wait: a NET_WAITING return here just means this slice ran out.
       The request stays in flight and the next loop continues waiting. */
    const NET_Status st = NET_WaitUntilConnected(req->sock, SEAT_POLL_TIMEOUT_MS);
    if (st == NET_WAITING) {
        return SEAT_PENDING;
    }

    /* Reached a real final state. Record it once and stop waiting. */
    req->finished = true;
    if (st == NET_SUCCESS) {
        req->result = SEAT_CONNECTED;
        /* Park the live connection as the seat and stop waiting on it. The
           caller claims ownership with SeatRequest_TakeSeat(); until then the
           request still owns it and Reset()/Reissue() will destroy it. */
        req->seat = req->sock;
        req->sock = NULL;
    } else {
        req->result = SEAT_FAILED;
        SeatRequest_AbandonSocket(req);
    }
    return req->result;
}

/*
 * Claim the connected seat after a SEAT_CONNECTED result. Ownership of the
 * socket transfers to the caller, which must destroy it when finished.
 * Returns NULL (and changes nothing) when there is no seat waiting.
 */
static NET_StreamSocket *SeatRequest_TakeSeat(SeatRequest *req)
{
    NET_StreamSocket *seat = req->seat;
    req->seat = NULL;
    return seat;
}

/*
 * Back out while the handshake is still pending. This is the player's
 * explicit cancel, and it ends the request exactly once.
 *
 * A request that already finished is left alone: a final result cannot be
 * taken back, so its sticky answer is returned instead.
 */
static SeatEvent SeatRequest_Cancel(SeatRequest *req)
{
    if (req->finished) {
        return req->result;
    }
    if (req->sock == NULL) {
        return SEAT_IDLE;
    }
    SeatRequest_AbandonSocket(req);
    req->finished = true;
    req->result = SEAT_CANCELLED;
    return req->result;
}

/* Consume a final result and return to idle, ready for a new request. Any
   seat not claimed with SeatRequest_TakeSeat() is destroyed here; a seat the
   caller already took is left untouched. */
static void SeatRequest_Reset(SeatRequest *req)
{
    SeatRequest_DestroyOwned(req);
    req->deadline = 0;
    req->finished = false;
    req->result = SEAT_IDLE;
}

/* ----------------------------------------------------------------------- */
/* Deterministic, headless self-test of the rules above.                   */
/* ----------------------------------------------------------------------- */

/* RFC 5737 documentation address: routed nowhere, so the SYN never answers
   and the handshake stays NET_WAITING for as long as we care to wait. */
#define TEST_BLACKHOLE_HOST "192.0.2.1"
/* A loopback port nothing listens on: the OS refuses immediately. */
#define TEST_REFUSED_PORT 1
/* Port we bind our own test server to. */
#define TEST_SERVER_PORT 48327

static int g_checks_failed = 0;

static void check(bool condition, const char *what)
{
    if (condition) {
        SDL_Log("  [ok] %s", what);
    } else {
        SDL_Log("  [FAIL] %s", what);
        g_checks_failed++;
    }
}

static NET_Address *resolve_or_null(const char *host)
{
    NET_Address *addr = NET_ResolveHostname(host);
    if (addr && NET_WaitUntilResolved(addr, 3000) == NET_FAILURE) {
        NET_UnrefAddress(addr);
        return NULL;
    }
    return addr;
}

/* Create a loopback server, trying a short run of ports if the first is
   taken. The port actually bound is written through bound_port so the client
   connects to the right place. */
static NET_Server *create_loopback_server(Uint16 port, Uint16 *bound_port)
{
    for (Uint16 p = port; p < (Uint16)(port + 8); p++) {
        NET_Server *srv = NET_CreateServer(NULL, p, 0);
        if (srv) {
            *bound_port = p;
            return srv;
        }
    }
    return NULL;
}

/* A short poll slice expiring must not end the request; waiting continues. */
static void test_short_slices_keep_waiting(NET_Address *blackhole)
{
    SDL_Log("short-wait slices do not end the request:");
    SeatRequest req;
    SDL_zero(req);
    check(SeatRequest_Reissue(&req, blackhole, TEST_REFUSED_PORT, SEAT_ENTRY_TIMEOUT_MS), "reissue starts a request");
    check(SeatRequest_Poll(&req) == SEAT_PENDING, "first expired slice reports PENDING");
    check(!req.finished, "request is not finished after a slice timeout");
    check(SeatRequest_Poll(&req) == SEAT_PENDING, "next loop keeps waiting (PENDING)");
    check(!req.finished, "still in flight across loops");
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "reset returns to idle");
}

/* Explicit cancel ends a pending request exactly once and sticks. */
static void test_explicit_cancel(NET_Address *blackhole)
{
    SDL_Log("explicit cancel ends a pending request once:");
    SeatRequest req;
    SDL_zero(req);
    SeatRequest_Reissue(&req, blackhole, TEST_REFUSED_PORT, SEAT_ENTRY_TIMEOUT_MS);
    check(SeatRequest_Poll(&req) == SEAT_PENDING, "handshake is pending");
    check(SeatRequest_Cancel(&req) == SEAT_CANCELLED, "cancel reports CANCELLED");
    check(req.finished && req.sock == NULL, "cancel finished the request and dropped the socket");
    check(SeatRequest_Poll(&req) == SEAT_CANCELLED, "later polls return the same single result");
    check(SeatRequest_Cancel(&req) == SEAT_CANCELLED, "a second cancel cannot replace the result");
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "reset after cancel returns to idle");
}

/* Only the whole-entry deadline, not a slice, ends the request as a timeout. */
static void test_entry_deadline(NET_Address *blackhole)
{
    SDL_Log("whole-entry timeout ends the request:");
    SeatRequest req;
    SDL_zero(req);
    const Uint32 small_timeout = 250;
    SeatRequest_Reissue(&req, blackhole, TEST_REFUSED_PORT, small_timeout);
    check(SeatRequest_Poll(&req) == SEAT_PENDING, "still pending within the entry deadline");

    SeatEvent ev = SEAT_PENDING;
    const Uint64 start = SDL_GetTicks();
    while (!req.finished && (SDL_GetTicks() - start) < (small_timeout + 2000)) {
        ev = SeatRequest_Poll(&req);
        if (ev != SEAT_PENDING) {
            break;
        }
    }
    check(ev == SEAT_TIMED_OUT, "deadline produces a single TIMED_OUT");
    check(req.finished, "the request is finished on timeout");
    check(SeatRequest_Poll(&req) == SEAT_TIMED_OUT, "timeout result is sticky, not re-evaluated");
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "reset after timeout returns to idle");
}

/* A refused connection yields exactly one failure result. */
static void test_connection_failure(NET_Address *loopback)
{
    SDL_Log("a failed connection reports one failure:");
    SeatRequest req;
    SDL_zero(req);
    SeatRequest_Reissue(&req, loopback, TEST_REFUSED_PORT, SEAT_ENTRY_TIMEOUT_MS);
    SeatEvent ev = SeatRequest_Poll(&req);  /* refusal arrives within a slice. */
    check(ev == SEAT_FAILED, "refused connection reports FAILED");
    check(req.finished && req.sock == NULL, "failed socket is cleaned up once");
    check(SeatRequest_Poll(&req) == SEAT_FAILED, "no second result on later polls");
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "reset after failure returns to idle");
}

/* A connected seat is handed over once; a reissued request only tracks the
   new socket, and an abandoned in-flight connection cannot satisfy it. */
static void test_connect_then_reissue(NET_Address *loopback, Uint16 server_port)
{
    SDL_Log("connect, hand off the seat, then reissue cleanly:");
    SeatRequest req;
    SDL_zero(req);
    check(SeatRequest_Reissue(&req, loopback, server_port, SEAT_ENTRY_TIMEOUT_MS), "reissue toward test server");

    SeatEvent ev = SEAT_PENDING;
    for (int i = 0; (ev == SEAT_PENDING) && (i < 20); i++) {
        ev = SeatRequest_Poll(&req);
    }
    check(ev == SEAT_CONNECTED, "server connection reports CONNECTED");
    NET_StreamSocket *seat = SeatRequest_TakeSeat(&req);  /* ownership transferred to the caller. */
    check(seat != NULL, "the live seat socket is handed to the caller");
    check(SeatRequest_Poll(&req) == SEAT_CONNECTED, "connected result stays sticky");
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "reset does not touch the caller's seat");
    check(NET_GetConnectionStatus(seat) == NET_SUCCESS, "caller still owns a working seat");

    /* Reissue: only the new connection may satisfy this request. */
    check(SeatRequest_Reissue(&req, loopback, server_port, SEAT_ENTRY_TIMEOUT_MS), "reissue creates a new request");
    ev = SEAT_PENDING;
    for (int i = 0; (ev == SEAT_PENDING) && (i < 20); i++) {
        ev = SeatRequest_Poll(&req);
    }
    check(ev == SEAT_CONNECTED, "new request is satisfied by its own new socket");
    NET_StreamSocket *seat2 = SeatRequest_TakeSeat(&req);
    check(seat2 != NULL && seat2 != seat, "reissued seat is a distinct new connection");
    NET_DestroyStreamSocket(seat2);
    NET_DestroyStreamSocket(seat);
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "idle after handing back both seats");
}

/* Reissuing while a handshake is still pending abandons the old connection,
   so only the new request's socket can ever produce its result. */
static void test_reissue_during_handshake(NET_Address *blackhole, NET_Address *loopback, Uint16 server_port)
{
    SDL_Log("reissue during handshake only accepts the new connection:");
    SeatRequest req;
    SDL_zero(req);
    SeatRequest_Reissue(&req, blackhole, TEST_REFUSED_PORT, SEAT_ENTRY_TIMEOUT_MS);
    check(SeatRequest_Poll(&req) == SEAT_PENDING, "first request is stuck pending");

    check(SeatRequest_Reissue(&req, loopback, server_port, SEAT_ENTRY_TIMEOUT_MS), "reissue swaps in a new connection");
    check(!req.finished, "new request starts pending again");
    SeatEvent ev = SEAT_PENDING;
    for (int i = 0; (ev == SEAT_PENDING) && (i < 20); i++) {
        ev = SeatRequest_Poll(&req);
    }
    check(ev == SEAT_CONNECTED, "result comes from the new request's socket, not the old one");
    NET_DestroyStreamSocket(SeatRequest_TakeSeat(&req));
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "idle after reissued handshake");
}

static int run_selftest(void)
{
    SDL_Log("Running seat-request self-test...");

    NET_Address *blackhole = resolve_or_null(TEST_BLACKHOLE_HOST);
    NET_Address *loopback = resolve_or_null("127.0.0.1");
    if (!blackhole || !loopback) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "self-test could not resolve test addresses: %s", SDL_GetError());
        if (blackhole) {
            NET_UnrefAddress(blackhole);
        }
        if (loopback) {
            NET_UnrefAddress(loopback);
        }
        return 1;
    }

    Uint16 server_port = 0;
    NET_Server *srv = create_loopback_server(TEST_SERVER_PORT, &server_port);
    if (!srv) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "self-test could not create a local server: %s", SDL_GetError());
        NET_UnrefAddress(blackhole);
        NET_UnrefAddress(loopback);
        return 1;
    }
    /* We deliberately never accept: a TCP connect still completes, and the
       accepted sockets accumulate harmlessly until the server is destroyed. */

    test_short_slices_keep_waiting(blackhole);
    test_explicit_cancel(blackhole);
    test_entry_deadline(blackhole);
    test_connection_failure(loopback);
    test_connect_then_reissue(loopback, server_port);
    test_reissue_during_handshake(blackhole, loopback, server_port);

    NET_DestroyServer(srv);
    NET_UnrefAddress(blackhole);
    NET_UnrefAddress(loopback);

    if (g_checks_failed) {
        SDL_Log("Self-test FAILED: %d check(s) did not hold.", g_checks_failed);
        return 1;
    }
    SDL_Log("Self-test passed.");
    return 0;
}

/* ----------------------------------------------------------------------- */
/* Interactive demo: J joins/rejoins a room, C cancels, Q quits.           */
/* ----------------------------------------------------------------------- */

static int run_interactive(const char *host, Uint16 port)
{
    NET_Address *addr = NET_ResolveHostname(host);
    if (!addr || NET_WaitUntilResolved(addr, 5000) == NET_FAILURE) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not resolve '%s': %s", host, SDL_GetError());
        if (addr) {
            NET_UnrefAddress(addr);
        }
        return 1;
    }

    SDL_Window *window = SDL_CreateWindow("SDL3_net seat request (J join, C cancel, Q quit)", 640, 360, 0);
    SDL_Renderer *renderer = SDL_CreateRenderer(window, NULL);
    if (!window || !renderer) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not create window/renderer: %s", SDL_GetError());
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        NET_UnrefAddress(addr);
        return 1;
    }

    SeatRequest req;
    SDL_zero(req);
    NET_StreamSocket *active_seat = NULL;  /* owned here after SEAT_CONNECTED. */
    bool done = false;

    SDL_Log("Press J to join (or rejoin), C to cancel a pending entry, Q to quit.");

    while (!done) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) {
                done = true;
            } else if (event.type == SDL_EVENT_KEY_DOWN) {
                switch (event.key.key) {
                    case SDLK_Q:
                    case SDLK_ESCAPE:
                        done = true;
                        break;
                    case SDLK_J:
                        if (active_seat) {  /* leave the current seat before rejoining. */
                            NET_DestroyStreamSocket(active_seat);
                            active_seat = NULL;
                        }
                        if (SeatRequest_Reissue(&req, addr, port, SEAT_ENTRY_TIMEOUT_MS)) {
                            SDL_Log("Joining room at %s:%u ...", host, (unsigned) port);
                        } else {
                            SDL_Log("Could not start entry request: %s", SDL_GetError());
                        }
                        break;
                    case SDLK_C:
                        if (!req.finished && req.sock) {
                            SDL_Log("Cancelling entry...");
                            SeatRequest_Cancel(&req);
                        } else {
                            SDL_Log("No pending entry to cancel.");
                        }
                        break;
                    default:
                        break;
                }
            }
        }

        /* One bounded step per frame; short waits never freeze the loop. */
        const SeatEvent ev = SeatRequest_Poll(&req);
        switch (ev) {
            case SEAT_CONNECTED:
                active_seat = SeatRequest_TakeSeat(&req);  /* take ownership of the live seat. */
                SeatRequest_Reset(&req);
                SDL_Log("Seat secured; you are in the room.");
                break;
            case SEAT_FAILED:
                SDL_Log("Entry failed: %s", SDL_GetError());
                SeatRequest_Reset(&req);
                break;
            case SEAT_CANCELLED:
                SDL_Log("Entry cancelled by player.");
                SeatRequest_Reset(&req);
                break;
            case SEAT_TIMED_OUT:
                SDL_Log("Entry timed out; the request is over. Press J to try again.");
                SeatRequest_Reset(&req);
                break;
            case SEAT_IDLE:
            case SEAT_PENDING:
                break;
        }

        /* Grey = idle, yellow = handshake in progress, green = seated. */
        if (active_seat) {
            SDL_SetRenderDrawColor(renderer, 0, 200, 0, 255);
        } else if (!SeatRequest_IsIdle(&req)) {
            SDL_SetRenderDrawColor(renderer, 220, 200, 0, 255);
        } else {
            SDL_SetRenderDrawColor(renderer, 90, 90, 90, 255);
        }
        SDL_RenderClear(renderer);
        SDL_RenderPresent(renderer);
    }

    NET_DestroyStreamSocket(active_seat);
    SeatRequest_Reset(&req);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    NET_UnrefAddress(addr);
    return 0;
}

int main(int argc, char **argv)
{
    const char *host = NULL;
    Uint16 port = 4321;
    bool selftest = false;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (SDL_strcmp(arg, "--selftest") == 0) {
            selftest = true;
        } else if (SDL_strcmp(arg, "--port") == 0 && i < (argc - 1)) {
            port = (Uint16) SDL_atoi(argv[++i]);
        } else if (SDL_strcmp(arg, "--help") == 0) {
            SDL_Log("USAGE: %s [--selftest] [--port X] <hostname|ip>", argv[0]);
            return 0;
        } else {
            host = arg;
        }
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_Init failed: %s", SDL_GetError());
        return 1;
    }
    if (!NET_Init()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "NET_Init failed: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    int rc;
    if (selftest) {
        rc = run_selftest();
    } else if (!host) {
        SDL_Log("USAGE: %s [--selftest] [--port X] <hostname|ip>", argv[0]);
        rc = 1;
    } else {
        rc = run_interactive(host, port);
    }

    NET_Quit();
    SDL_Quit();
    return rc;
}
