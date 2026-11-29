/*
 * Room join demo: one entry request can try every access address a room
 * announced, on both address families, while a single wait budget is shared
 * by all of those attempts.
 *
 * On a dual-stack LAN the same room name can be announced with several
 * access addresses. The lobby collects these announcements in the order it
 * discovered them, and joining a room by name walks the announced endpoints
 * in that same order. Each endpoint gets an equal share of whatever budget is
 * left, so an endpoint that never answers can't starve the endpoints
 * announced after it, and no attempt restarts the entry's overall deadline.
 *
 * Once seated, the request reports the peer that was actually reached
 * (NET_GetStreamSocketAddress), which is not necessarily the first announced
 * endpoint, together with the discovery order of the announcement that
 * answered. That way the lobby can explain which of its discovered matches
 * the player ended up in.
 *
 * The entry request follows these rules:
 *
 *   1. A request produces at most one final seat result. Polling it again
 *      after it finished hands back the same result, never a second one.
 *      SeatRequest_Reset() is what moves back to the idle state.
 *   2. The wait budget is set once, when the entry starts. It is shared by
 *      every endpoint the entry tries; a short poll slice merely reports
 *      pending, so the next game update keeps waiting.
 *   3. When an endpoint is refused, fails to resolve, or uses up its share
 *      of the budget without answering, the request moves on to the next
 *      announced endpoint. Only when the whole budget is gone, or every
 *      endpoint has been tried, does the request end.
 *   4. The request ends only when the player explicitly cancels it, the
 *      shared budget runs out, an endpoint connects, or every endpoint was
 *      tried without success.
 *   5. Reissuing a request abandons the old in-flight connections, so a late
 *      result from the old request can never satisfy the new one.
 *
 * Run with --selftest for the headless checks of the rules above. The
 * interactive demo takes announcements in discovery order as
 * "--announce room=endpoint" arguments, then the room name to join:
 *
 *   room-join --announce blue=[::1]:4321 --announce blue=127.0.0.1:4321 blue
 *
 * In the interactive demo, J joins (or rejoins), C cancels a pending entry,
 * and Q quits.
 *
 * This is demonstration code; don't use it as-is for anything serious!
 */

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3_net/SDL_net.h>

/* How long one Poll() may block. Bounding this keeps the main loop ticking
   so input (like the cancel key) is noticed instead of blocking forever. */
#define SEAT_POLL_TIMEOUT_MS 100

/* Default cap on one whole entry attempt. Only this deadline, not a single
   poll timeout, can end the request as a timeout. */
#define SEAT_ENTRY_TIMEOUT_MS 8000

/* Small fixed limits for the demo's lobby and for a single entry. */
#define SEAT_MAX_ANNOUNCEMENTS 32
#define SEAT_MAX_ENDPOINTS 32

/* What a seat request is currently telling the caller. */
typedef enum SeatEvent
{
    SEAT_IDLE,         /* no request is in flight (only ever reported when idle). */
    SEAT_PENDING,      /* entry in progress; poll again on the next update. */
    SEAT_CONNECTED,    /* final: the seat is yours; claim it with TakeSeat(). */
    SEAT_NO_ENDPOINTS, /* final: the room has no announced endpoints. */
    SEAT_FAILED,       /* final: every announced endpoint was tried. */
    SEAT_CANCELLED,    /* final: the player backed out during the entry. */
    SEAT_TIMED_OUT     /* final: the whole entry budget elapsed. */
} SeatEvent;

/* One access address the lobby discovered for a room. The order these were
   added to the lobby is the discovery order. */
typedef struct RoomAnnouncement
{
    char *room;   /* the announced room name. */
    char *host;   /* the announced address, as text (hostname or numeric). */
    Uint16 port;  /* the port that goes with the address. */
} RoomAnnouncement;

/* Every announcement the lobby has seen, in discovery order. */
typedef struct RoomLobby
{
    RoomAnnouncement announcements[SEAT_MAX_ANNOUNCEMENTS];
    int num_announcements;
} RoomLobby;

/* One announced endpoint a request can try. Resolution starts when the
   request begins, and takes from that endpoint's share of the budget. */
typedef struct SeatEndpoint
{
    NET_Address *addr;        /* resolve job for the announced host. */
    char *announced_host;     /* copy of the announced host, for reporting. */
    Uint16 announced_port;    /* the announced port. */
    int discovery_index;      /* lobby position of this announcement. */
    int room_index;           /* position among this room's announcements. */
} SeatEndpoint;

/* One in-flight entry request. Zero it, then call SeatRequest_Reissue()
   to start. All access stays on the main thread. */
typedef struct SeatRequest
{
    SeatEndpoint endpoints[SEAT_MAX_ENDPOINTS];
    int num_endpoints;
    int endpoint;             /* endpoint currently being tried. */
    bool active;              /* true between Reissue() and Reset(). */
    char *room;               /* room this request is for, for messages. */

    NET_StreamSocket *sock;   /* in-flight connection, if one is open. */
    NET_StreamSocket *seat;   /* connected socket, held until TakeSeat(). */
    Uint64 deadline;          /* SDL_GetTicks() value that ends the request. */
    Uint64 endpoint_deadline; /* when this endpoint's budget share is over. */

    bool finished;            /* true once a final result was produced. */
    SeatEvent result;         /* the sticky final result, until Reset(). */

    /* What the successful connection actually reached, for the lobby. */
    char seat_peer[128];      /* NET_GetStreamSocketAddress() as text. */
    char seat_announced[300]; /* the announcement that answered. */
    Uint16 seat_port;
    int seat_discovery_index;
    int seat_room_index;
    int seat_num_room_endpoints;
} SeatRequest;

/* ----------------------------------------------------------------------- */
/* Lobby bookkeeping.                                                      */
/* ----------------------------------------------------------------------- */

/* Write "host:port" to buf, putting IPv6 hosts in brackets so the result
   reads the same way it is typed on the command line. */
static void format_endpoint(char *buf, size_t buflen, const char *host, Uint16 port)
{
    if (SDL_strchr(host, ':') != NULL) {  /* a bare IPv6 address needs brackets. */
        SDL_snprintf(buf, buflen, "[%s]:%u", host, (unsigned) port);
    } else {
        SDL_snprintf(buf, buflen, "%s:%u", host, (unsigned) port);
    }
}

/* Record one discovered access address for a room. Returns the discovery
   order of the announcement, or -1 when the lobby is full. */
static int Lobby_Announce(RoomLobby *lobby, const char *room, const char *host, Uint16 port)
{
    if (lobby->num_announcements >= SEAT_MAX_ANNOUNCEMENTS) {
        return -1;  /* a real lobby would evict the oldest stale room here. */
    }

    RoomAnnouncement *ann = &lobby->announcements[lobby->num_announcements];
    ann->room = SDL_strdup(room);
    ann->host = SDL_strdup(host);
    if (!ann->room || !ann->host) {
        SDL_free(ann->room);
        SDL_free(ann->host);
        return -1;
    }
    ann->port = port;
    return lobby->num_announcements++;
}

/* Count how many endpoints were announced for a room. */
static int Lobby_CountRoom(const RoomLobby *lobby, const char *room)
{
    int count = 0;
    for (int i = 0; i < lobby->num_announcements; i++) {
        if (SDL_strcmp(lobby->announcements[i].room, room) == 0) {
            count++;
        }
    }
    return count;
}

static void Lobby_Destroy(RoomLobby *lobby)
{
    for (int i = 0; i < lobby->num_announcements; i++) {
        SDL_free(lobby->announcements[i].room);
        SDL_free(lobby->announcements[i].host);
    }
    lobby->num_announcements = 0;
}

/* Log the discovered endpoints for a room, in discovery order. */
static void Lobby_LogRoom(const RoomLobby *lobby, const char *room)
{
    int ordinal = 0;
    SDL_Log("Lobby: discovered %d endpoint(s) for room '%s':", Lobby_CountRoom(lobby, room), room);
    for (int i = 0; i < lobby->num_announcements; i++) {
        const RoomAnnouncement *ann = &lobby->announcements[i];
        char endpoint[300];
        if (SDL_strcmp(ann->room, room) != 0) {
            continue;
        }
        format_endpoint(endpoint, sizeof (endpoint), ann->host, ann->port);
        SDL_Log("  endpoint %d: %s (announcement #%d in discovery order)",
                ordinal + 1, endpoint, i);
        ordinal++;
    }
}

/* Explain which discovered match the request ended up in. The endpoint is
   identified by its place among the room's announcements, and the
   announcement itself by its place in the lobby's discovery order. */
static void Lobby_LogSeat(const SeatRequest *req)
{
    char peer[300];
    if (req->result != SEAT_CONNECTED) {
        return;
    }
    format_endpoint(peer, sizeof (peer), req->seat_peer, req->seat_port);
    SDL_Log("Lobby: joined '%s' at %s (endpoint %d of %d announced; announcement #%d in discovery order, announced as %s)",
            req->room, peer, req->seat_room_index + 1, req->seat_num_room_endpoints,
            req->seat_discovery_index, req->seat_announced);
}

/* ----------------------------------------------------------------------- */
/* One seat request.                                                       */
/* ----------------------------------------------------------------------- */

static void SeatRequest_Reset(SeatRequest *req);

static void SeatRequest_ReleaseEndpoints(SeatRequest *req)
{
    for (int i = 0; i < req->num_endpoints; i++) {
        NET_UnrefAddress(req->endpoints[i].addr);
        SDL_free(req->endpoints[i].announced_host);
    }
    req->num_endpoints = 0;
    req->endpoint = 0;
}

static void SeatRequest_AbandonSocket(SeatRequest *req)
{
    if (req->sock) {
        NET_DestroyStreamSocket(req->sock);
        req->sock = NULL;
    }
}

static void SeatRequest_DestroyOwned(SeatRequest *req)
{
    SeatRequest_AbandonSocket(req);
    if (req->seat) {
        NET_DestroyStreamSocket(req->seat);
        req->seat = NULL;
    }
}

static void SeatRequest_Finish(SeatRequest *req, SeatEvent result)
{
    req->finished = true;
    req->result = result;
}

/* True when no request is in flight and no result is waiting to be read. */
static bool SeatRequest_IsIdle(const SeatRequest *req)
{
    return !req->active && (req->sock == NULL) && (req->seat == NULL) && !req->finished;
}

/* Drop the endpoint currently being tried and move on to the next announced
   one. The next Poll() decides whether it can be tried or the room is done. */
static void SeatRequest_NextEndpoint(SeatRequest *req)
{
    SeatRequest_AbandonSocket(req);
    req->endpoint++;
    req->endpoint_deadline = 0;
}

/*
 * Begin a fresh entry request for a room, replacing anything already in
 * flight. The old connections (if any) are torn down first, so they can never
 * deliver a result for the new request.
 *
 * The room's announcements are snapshotted here, in discovery order, so
 * announcements that show up while this request is in flight can't reorder
 * it. The whole entry gets one deadline; each endpoint gets a share of what
 * is left when it starts.
 *
 * Returns false only if the request couldn't be set up at all. A room with
 * no announcements is not an error: Poll() reports SEAT_NO_ENDPOINTS.
 */
static bool SeatRequest_Reissue(SeatRequest *req, const RoomLobby *lobby, const char *room, Uint32 entry_timeout_ms)
{
    if (!lobby || !room) {
        SDL_InvalidParamError(!room ? "room" : "lobby");
        return false;
    }

    SeatRequest_Reset(req);

    req->room = SDL_strdup(room);
    if (!req->room) {
        return false;
    }

    req->active = true;
    req->deadline = SDL_GetTicks() + entry_timeout_ms;

    for (int i = 0; (i < lobby->num_announcements) && (req->num_endpoints < SEAT_MAX_ENDPOINTS); i++) {
        const RoomAnnouncement *ann = &lobby->announcements[i];
        if (SDL_strcmp(ann->room, room) != 0) {
            continue;
        }

        NET_Address *addr = NET_ResolveHostname(ann->host);
        if (!addr) {
            continue;  /* this announcement can never be reached. */
        }

        SeatEndpoint *ep = &req->endpoints[req->num_endpoints];
        ep->announced_host = SDL_strdup(ann->host);
        if (!ep->announced_host) {
            NET_UnrefAddress(addr);
            continue;
        }
        ep->addr = addr;
        ep->announced_port = ann->port;
        ep->discovery_index = i;
        ep->room_index = req->num_endpoints;
        req->num_endpoints++;
    }

    req->seat_discovery_index = -1;
    req->seat_room_index = -1;
    req->seat_num_room_endpoints = req->num_endpoints;
    return true;
}

/*
 * Advance the request by at most one short main-loop step.
 *
 * Returns the current event: SEAT_PENDING means "call me again on the next
 * update"; anything else is the answer. A final result is reported exactly
 * once per request and stays reported until SeatRequest_Reset().
 */
static SeatEvent SeatRequest_Poll(SeatRequest *req)
{
    if (!req) {
        SDL_InvalidParamError("req");
        return SEAT_FAILED;
    }
    if (!req->active) {
        return SEAT_IDLE;
    }
    if (req->finished) {
        return req->result;  /* sticky: never produce a second final result. */
    }
    if (req->num_endpoints == 0) {
        SDL_SetError("No announced endpoint for room '%s'", req->room ? req->room : "?");
        SeatRequest_Finish(req, SEAT_NO_ENDPOINTS);
        return req->result;
    }

    while (true) {
        const Uint64 now = SDL_GetTicks();

        /* The whole-entry deadline is checked first, so a request that ran out
           of its shared budget ends as a timeout. */
        if (now >= req->deadline) {
            SeatRequest_AbandonSocket(req);
            SDL_SetError("Entry for room '%s' used up its wait budget", req->room);
            SeatRequest_Finish(req, SEAT_TIMED_OUT);
            return req->result;
        }

        if (req->endpoint >= req->num_endpoints) {
            SeatRequest_AbandonSocket(req);
            SDL_SetError("No announced endpoint for room '%s' accepted the connection", req->room);
            SeatRequest_Finish(req, SEAT_FAILED);
            return req->result;
        }

        /* Start this endpoint's slice of the shared budget the first time we
           touch it. Dividing what's left by the endpoints still untried means
           an endpoint that never answers can't starve the ones behind it. */
        if (req->endpoint_deadline == 0) {
            const Uint64 remaining = req->deadline - now;
            const Uint64 remaining_endpoints = (Uint64) (req->num_endpoints - req->endpoint);
            Uint64 share = remaining / remaining_endpoints;
            if (share == 0) {
                share = 1;
            }
            req->endpoint_deadline = now + share;
            if (req->endpoint_deadline > req->deadline) {
                req->endpoint_deadline = req->deadline;
            }
        }

        /* This endpoint used up its share without answering: try the next
           announced endpoint, still inside the same entry budget. */
        if (now >= req->endpoint_deadline) {
            SeatRequest_NextEndpoint(req);
            continue;
        }

        Uint64 wait = req->endpoint_deadline - now;
        if (wait > (Uint64) SEAT_POLL_TIMEOUT_MS) {
            wait = (Uint64) SEAT_POLL_TIMEOUT_MS;
        }

        SeatEndpoint *ep = &req->endpoints[req->endpoint];

        /* Resolution takes from the same budget as the connection itself. An
           announcement that doesn't resolve in its share is skipped. */
        NET_Status st = NET_GetAddressStatus(ep->addr);
        if (st == NET_WAITING) {
            st = NET_WaitUntilResolved(ep->addr, (Sint32) wait);
            if (st == NET_WAITING) {
                return SEAT_PENDING;
            }
        }
        if (st == NET_FAILURE) {
            SDL_ClearError();  /* one unreachable announcement isn't final. */
            SeatRequest_NextEndpoint(req);
            continue;
        }

        if (!req->sock) {
            req->sock = NET_CreateClient(ep->addr, ep->announced_port, 0);
            if (!req->sock) {
                SDL_ClearError();
                SeatRequest_NextEndpoint(req);
                continue;
            }
        }

        /* Wait no longer than this endpoint's share (and no longer than one
           short slice), so a slow endpoint still leaves budget for the rest
           and the main loop keeps ticking. */
        st = NET_WaitUntilConnected(req->sock, (Sint32) wait);
        if (st == NET_WAITING) {
            return SEAT_PENDING;
        }
        if (st == NET_FAILURE) {
            SDL_ClearError();
            SeatRequest_NextEndpoint(req);
            continue;
        }

        /* Connected. Report the peer this connection actually reached, which
           is not necessarily the first announced endpoint. */
        req->seat = req->sock;
        req->sock = NULL;
        req->seat_port = ep->announced_port;
        req->seat_discovery_index = ep->discovery_index;
        req->seat_room_index = ep->room_index;
        req->seat_num_room_endpoints = req->num_endpoints;
        format_endpoint(req->seat_announced, sizeof (req->seat_announced),
                        ep->announced_host, ep->announced_port);

        NET_Address *peer = NET_GetStreamSocketAddress(req->seat);
        if (peer) {
            const char *peerstr = NET_GetAddressString(peer);
            SDL_snprintf(req->seat_peer, sizeof (req->seat_peer), "%s", peerstr ? peerstr : "?");
            NET_UnrefAddress(peer);
        } else {
            SDL_snprintf(req->seat_peer, sizeof (req->seat_peer), "?");
        }

        SeatRequest_Finish(req, SEAT_CONNECTED);
        return req->result;
    }
}

/* Claim the connected seat after SEAT_CONNECTED. Ownership of the socket
   moves to the caller, which must destroy it when finished. Returns NULL
   (and changes nothing) when there is no seat waiting. */
static NET_StreamSocket *SeatRequest_TakeSeat(SeatRequest *req)
{
    NET_StreamSocket *seat = req->seat;
    req->seat = NULL;
    return seat;
}

/* Back out while the entry is pending. This is the player's explicit cancel,
   and it ends the request exactly once. A request that already finished is
   left alone: a final result cannot be taken back. */
static SeatEvent SeatRequest_Cancel(SeatRequest *req)
{
    if (!req->active) {
        return SEAT_IDLE;
    }
    if (req->finished) {
        return req->result;
    }
    SeatRequest_DestroyOwned(req);
    SeatRequest_Finish(req, SEAT_CANCELLED);
    return req->result;
}

/* Consume a final result and return to idle, ready for a new request. Any
   seat not claimed with SeatRequest_TakeSeat() is destroyed here; a seat the
   caller already took is left untouched. */
static void SeatRequest_Reset(SeatRequest *req)
{
    SeatRequest_DestroyOwned(req);
    SeatRequest_ReleaseEndpoints(req);
    SDL_free(req->room);
    SDL_zero(*req);
}

/* ----------------------------------------------------------------------- */
/* Deterministic, headless self-test of the rules above.                   */
/* ----------------------------------------------------------------------- */

/* RFC 5737 documentation address: routed nowhere, so the SYN never answers
   and the handshake stays pending for as long as we care to wait. */
#define TEST_BLACKHOLE_HOST "192.0.2.1"
/* A loopback port nothing listens on: the OS refuses immediately. */
#define TEST_REFUSED_PORT 1
/* Port we first try to bind our own test server to. */
#define TEST_SERVER_PORT 48391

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
    if (addr && (NET_WaitUntilResolved(addr, 3000) == NET_FAILURE)) {
        NET_UnrefAddress(addr);
        return NULL;
    }
    return addr;
}

/* Create a loopback server, trying a short run of ports if the first is
   taken. The port actually bound is written through bound_port. */
static NET_Server *create_loopback_server(NET_Address *loopback, Uint16 port, Uint16 *bound_port)
{
    for (Uint16 p = port; p < (Uint16) (port + 8); p++) {
        NET_Server *srv = NET_CreateServer(loopback, p, 0);
        if (srv) {
            *bound_port = p;
            return srv;
        }
    }
    return NULL;
}

/* Poll a request in short steps until it produces a final result, or the
   allotted wall-clock time runs out. */
static SeatEvent poll_until_final(SeatRequest *req, Uint64 limit_ms, Uint64 *elapsed_ms)
{
    const Uint64 start = SDL_GetTicks();
    SeatEvent result = SEAT_PENDING;
    while ((result == SEAT_PENDING) && ((SDL_GetTicks() - start) < limit_ms)) {
        result = SeatRequest_Poll(req);
    }
    if (elapsed_ms) {
        *elapsed_ms = SDL_GetTicks() - start;
    }
    return result;
}

/* A fresh, unused request is idle, and polling it must not invent a result. */
static void test_idle_request(void)
{
    SDL_Log("an idle request reports idle:");
    SeatRequest req;
    SDL_zero(req);
    check(SeatRequest_IsIdle(&req), "a zeroed request is idle");
    check(SeatRequest_Poll(&req) == SEAT_IDLE, "polling an idle request stays idle");
    check(SeatRequest_Poll(&req) == SEAT_IDLE, "it doesn't start an entry by itself");
    check(SeatRequest_Cancel(&req) == SEAT_IDLE, "cancelling an idle request is a no-op");
    check(SeatRequest_IsIdle(&req), "still idle");
}

/* The room's first endpoint refuses; one request must move on to the next
   announced endpoint and report the peer it actually reached. */
static void test_falls_back_past_refused(const RoomLobby *lobby, Uint16 server_port)
{
    SDL_Log("a refused endpoint is skipped inside one entry:");
    SeatRequest req;
    SDL_zero(req);
    check(SeatRequest_Reissue(&req, lobby, "refused-first", SEAT_ENTRY_TIMEOUT_MS), "the request starts");
    check(poll_until_final(&req, 5000, NULL) == SEAT_CONNECTED, "the second announced endpoint seats the player");
    check(req.seat_room_index == 1, "the answer came from the room's second announcement");
    check(req.seat_discovery_index == 1, "the lobby's discovery order explains which match was joined");
    check(SDL_strcmp(req.seat_peer, "127.0.0.1") == 0, "the reported peer is the address actually reached");
    check(req.seat_port == server_port, "the reported port is the one actually reached");
    check(SeatRequest_Poll(&req) == SEAT_CONNECTED, "a finished request keeps reporting its single result");
    NET_StreamSocket *seat = SeatRequest_TakeSeat(&req);
    check(seat != NULL, "the live seat is handed to the caller");
    check(NET_GetConnectionStatus(seat) == NET_SUCCESS, "the caller owns a working seat");
    NET_DestroyStreamSocket(seat);
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "reset returns to idle");
}

/* The dual-stack case this demo exists for: the first announced address is
   IPv6 and refuses, the second is IPv4 and answers. One entry must walk from
   the first family to the second, and report the IPv4 peer it really got. */
static void test_crosses_address_families(const RoomLobby *lobby, NET_Address *v6_loopback, Uint16 server_port)
{
    if (!v6_loopback) {
        SDL_Log("cross-address-family fallback skipped: no IPv6 loopback on this machine.");
        return;
    }

    SDL_Log("one entry walks from a refused IPv6 endpoint to an IPv4 one:");
    SeatRequest req;
    SDL_zero(req);
    check(SeatRequest_Reissue(&req, lobby, "v6-first", SEAT_ENTRY_TIMEOUT_MS), "the request starts");
    Uint64 elapsed = 0;
    check(poll_until_final(&req, 5000, &elapsed) == SEAT_CONNECTED, "the IPv4 endpoint behind the IPv6 one seats the player");
    check(req.seat_room_index == 1, "the seat came from the room's IPv4 announcement");
    check(SDL_strcmp(req.seat_peer, "127.0.0.1") == 0, "the lobby reports the IPv4 peer that was really reached");
    check(req.seat_port == server_port, "the reported port belongs to the endpoint that answered");
    check(elapsed < SEAT_ENTRY_TIMEOUT_MS, "the whole walk stayed inside one entry budget");
    NET_DestroyStreamSocket(SeatRequest_TakeSeat(&req));
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "reset after crossing families returns to idle");
}

/* A silent endpoint may only use its share of the budget; the endpoint behind
   it still gets tried and connects before the entry budget is gone. */
static void test_blackhole_uses_only_its_share(const RoomLobby *lobby)
{
    SDL_Log("a silent endpoint only costs its share of the shared budget:");
    SeatRequest req;
    SDL_zero(req);
    check(SeatRequest_Reissue(&req, lobby, "blackhole-first", 4000), "the request starts with a 4s budget");
    Uint64 elapsed = 0;
    check(poll_until_final(&req, 6000, &elapsed) == SEAT_CONNECTED, "the later announced endpoint still seats the player");
    check(req.seat_room_index == 1, "the seat came from the second announcement");
    check(elapsed < 4000, "one entry never restarts the budget for each endpoint");
    NET_DestroyStreamSocket(SeatRequest_TakeSeat(&req));
    SeatRequest_Reset(&req);
}

/* When nothing ever answers, the shared budget ends the request once. */
static void test_short_budget_ends_the_request(const RoomLobby *lobby)
{
    SDL_Log("the shared budget ends a request that never answers:");
    SeatRequest req;
    SDL_zero(req);
    check(SeatRequest_Reissue(&req, lobby, "all-silent", 1200), "the request starts with a 1.2s budget");
    Uint64 elapsed = 0;
    const SeatEvent result = poll_until_final(&req, 4000, &elapsed);
    check((result == SEAT_TIMED_OUT) || (result == SEAT_FAILED), "an unanswered request ends without a seat");
    check(result != SEAT_CONNECTED, "no seat was invented");
    check(elapsed < (1200 + 1500), "the request did not exceed its shared budget by much");
    check(SeatRequest_Poll(&req) == result, "the final result is sticky");
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "reset after the budget ran out returns to idle");
}

/* A room the lobby never heard of is reported without trying anything. */
static void test_unknown_room(const RoomLobby *lobby)
{
    SDL_Log("a room with no announcements has no endpoints to try:");
    SeatRequest req;
    SDL_zero(req);
    check(SeatRequest_Reissue(&req, lobby, "nobody-announced-this", SEAT_ENTRY_TIMEOUT_MS), "the request starts");
    check(SeatRequest_Poll(&req) == SEAT_NO_ENDPOINTS, "no announcement is reported as such");
    check(SeatRequest_Poll(&req) == SEAT_NO_ENDPOINTS, "the result is sticky");
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "reset returns to idle");
}

/* Cancelling during the entry ends it once. Reissuing only accepts the new
   request's connections, even while the old one is still pending. */
static void test_cancel_and_reissue(const RoomLobby *lobby)
{
    SDL_Log("cancel ends a pending entry, and a reissue only accepts the new one:");
    SeatRequest req;
    SDL_zero(req);
    SeatRequest_Reissue(&req, lobby, "all-silent", SEAT_ENTRY_TIMEOUT_MS);
    check(SeatRequest_Poll(&req) == SEAT_PENDING, "a silent request is pending");
    check(SeatRequest_Cancel(&req) == SEAT_CANCELLED, "cancel reports CANCELLED");
    check(req.sock == NULL, "cancel dropped the in-flight connection");
    check(SeatRequest_Poll(&req) == SEAT_CANCELLED, "later polls return the same single result");
    check(SeatRequest_Cancel(&req) == SEAT_CANCELLED, "a second cancel cannot replace the result");
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "reset after cancel returns to idle");

    /* Start silent, then reissue toward the room that answers. Only the new
       request's connections may satisfy it. */
    SeatRequest_Reissue(&req, lobby, "all-silent", SEAT_ENTRY_TIMEOUT_MS);
    check(SeatRequest_Poll(&req) == SEAT_PENDING, "the first request is stuck pending");
    check(SeatRequest_Reissue(&req, lobby, "refused-first", SEAT_ENTRY_TIMEOUT_MS), "a reissue swaps in a new request");
    check(req.endpoint == 0, "the new request starts at its first announced endpoint");
    check(poll_until_final(&req, 5000, NULL) == SEAT_CONNECTED, "the new request seats the player");
    check(req.seat_discovery_index == 1, "the seat came from the new request's announcement, not the old one");
    NET_DestroyStreamSocket(SeatRequest_TakeSeat(&req));
    SeatRequest_Reset(&req);
    check(SeatRequest_IsIdle(&req), "idle after the reissued request");
}

static int run_selftest(void)
{
    SDL_Log("Running seat-request self-test...");
    g_checks_failed = 0;

    NET_Address *loopback = resolve_or_null("127.0.0.1");
    if (!loopback) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "self-test could not resolve loopback: %s", SDL_GetError());
        return 1;
    }
    NET_Address *v6_loopback = resolve_or_null("::1");  /* optional; the dual-stack test needs it. */

    Uint16 server_port = 0;
    NET_Server *srv = create_loopback_server(loopback, TEST_SERVER_PORT, &server_port);
    if (!srv) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "self-test could not create a local server: %s", SDL_GetError());
        NET_UnrefAddress(v6_loopback);
        NET_UnrefAddress(loopback);
        return 1;
    }
    /* We deliberately never accept: a TCP connect still completes, and the
       accepted sockets accumulate harmlessly until the server is destroyed. */

    /* The lobby discovers the same room at several access addresses. The
       order of these calls is the discovery order. */
    RoomLobby lobby;
    SDL_zero(lobby);
    Lobby_Announce(&lobby, "refused-first", "127.0.0.1", TEST_REFUSED_PORT);  /* discovery index 0 */
    Lobby_Announce(&lobby, "refused-first", "127.0.0.1", server_port);       /* discovery index 1 */
    Lobby_Announce(&lobby, "blackhole-first", TEST_BLACKHOLE_HOST, TEST_REFUSED_PORT);  /* 2 */
    Lobby_Announce(&lobby, "blackhole-first", "127.0.0.1", server_port);     /* 3 */
    Lobby_Announce(&lobby, "all-silent", TEST_BLACKHOLE_HOST, TEST_REFUSED_PORT);  /* 4 */
    Lobby_Announce(&lobby, "all-silent", TEST_BLACKHOLE_HOST, TEST_REFUSED_PORT);  /* 5 */
    Lobby_Announce(&lobby, "v6-first", "::1", TEST_REFUSED_PORT);            /* 6 */
    Lobby_Announce(&lobby, "v6-first", "127.0.0.1", server_port);            /* 7 */

    test_idle_request();
    test_falls_back_past_refused(&lobby, server_port);
    test_crosses_address_families(&lobby, v6_loopback, server_port);
    test_blackhole_uses_only_its_share(&lobby);
    test_short_budget_ends_the_request(&lobby);
    test_unknown_room(&lobby);
    test_cancel_and_reissue(&lobby);

    Lobby_Destroy(&lobby);
    NET_DestroyServer(srv);
    NET_UnrefAddress(v6_loopback);
    NET_UnrefAddress(loopback);

    if (g_checks_failed) {
        SDL_Log("Self-test FAILED: %d check(s) did not hold.", g_checks_failed);
        return 1;
    }
    SDL_Log("Self-test passed.");
    return 0;
}

/* ----------------------------------------------------------------------- */
/* Interactive demo: J joins (or rejoins) the room, C cancels, Q quits.    */
/* ----------------------------------------------------------------------- */

/* Parse "host:port", with IPv6 hosts written in brackets ("[::1]:4321"). */
static bool parse_endpoint(const char *text, char *host, size_t hostlen, Uint16 *port)
{
    const char *colon = NULL;

    if (text[0] == '[') {
        const char *close = SDL_strchr(text + 1, ']');
        if (!close || (close[1] != ':')) {
            return false;
        }
        const size_t len = (size_t) (close - (text + 1));
        if (len >= hostlen) {
            return false;
        }
        SDL_memcpy(host, text + 1, len);
        host[len] = '\0';
        colon = close + 1;
    } else {
        colon = SDL_strrchr(text, ':');
        if (!colon) {
            return false;
        }
        const size_t len = (size_t) (colon - text);
        if (len >= hostlen) {
            return false;
        }
        SDL_memcpy(host, text, len);
        host[len] = '\0';
    }

    const int parsed = SDL_atoi(colon + 1);
    if ((parsed <= 0) || (parsed > 65535)) {
        return false;
    }
    *port = (Uint16) parsed;
    return true;
}

static int run_interactive(const RoomLobby *lobby, const char *room, Uint32 entry_timeout_ms)
{
    if (Lobby_CountRoom(lobby, room) == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "No announcement for room '%s'.", room);
        return 1;
    }

    Lobby_LogRoom(lobby, room);

    SDL_Window *window = SDL_CreateWindow("SDL3_net room join (J join, C cancel, Q quit)", 640, 360, 0);
    SDL_Renderer *renderer = SDL_CreateRenderer(window, NULL);
    if (!window || !renderer) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not create window/renderer: %s", SDL_GetError());
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        return 1;
    }

    SeatRequest req;
    SDL_zero(req);
    NET_StreamSocket *active_seat = NULL;  /* owned here after SEAT_CONNECTED. */
    bool done = false;

    SDL_Log("Press J to join (or rejoin) '%s', C to cancel a pending entry, Q to quit.", room);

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
                        if (SeatRequest_Reissue(&req, lobby, room, entry_timeout_ms)) {
                            SDL_Log("Joining '%s' ...", room);
                        } else {
                            SDL_Log("Could not start the entry: %s", SDL_GetError());
                        }
                        break;
                    case SDLK_C:
                        if (!req.finished && req.active) {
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
        switch (SeatRequest_Poll(&req)) {
            case SEAT_CONNECTED:
                active_seat = SeatRequest_TakeSeat(&req);  /* take ownership of the live seat. */
                Lobby_LogSeat(&req);
                SeatRequest_Reset(&req);
                break;
            case SEAT_NO_ENDPOINTS:
                SDL_Log("Entry failed: %s", SDL_GetError());
                SeatRequest_Reset(&req);
                break;
            case SEAT_FAILED:
                SDL_Log("Entry failed: %s", SDL_GetError());
                SeatRequest_Reset(&req);
                break;
            case SEAT_CANCELLED:
                SDL_Log("Entry cancelled by the player.");
                SeatRequest_Reset(&req);
                break;
            case SEAT_TIMED_OUT:
                SDL_Log("Entry timed out; press J to try again.");
                SeatRequest_Reset(&req);
                break;
            case SEAT_IDLE:
            case SEAT_PENDING:
                break;
        }

        /* Grey = idle, yellow = entry in progress, green = seated. */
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
    return 0;
}

int main(int argc, char **argv)
{
    const char *room = NULL;
    RoomLobby lobby;
    Uint32 entry_timeout_ms = SEAT_ENTRY_TIMEOUT_MS;
    bool selftest = false;
    bool bad_args = false;

    SDL_zero(lobby);

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (SDL_strcmp(arg, "--selftest") == 0) {
            selftest = true;
        } else if ((SDL_strcmp(arg, "--announce") == 0) && (i < (argc - 1))) {
            const char *spec = argv[++i];
            const char *eq = SDL_strchr(spec, '=');
            char roombuf[128];
            char hostbuf[256];
            Uint16 port = 0;
            if (!eq || ((size_t) (eq - spec) >= sizeof (roombuf)) ||
                !parse_endpoint(eq + 1, hostbuf, sizeof (hostbuf), &port)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Bad --announce '%s' (expected room=host:port).", spec);
                bad_args = true;
                break;
            }
            SDL_memcpy(roombuf, spec, (size_t) (eq - spec));
            roombuf[eq - spec] = '\0';
            if (Lobby_Announce(&lobby, roombuf, hostbuf, port) < 0) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not remember announcement '%s'.", spec);
                bad_args = true;
                break;
            }
        } else if ((SDL_strcmp(arg, "--budget") == 0) && (i < (argc - 1))) {
            const int ms = SDL_atoi(argv[++i]);
            if (ms <= 0) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Bad --budget '%s'.", argv[i]);
                bad_args = true;
                break;
            }
            entry_timeout_ms = (Uint32) ms;
        } else if (SDL_strcmp(arg, "--help") == 0) {
            SDL_Log("USAGE: %s [--selftest] [--budget MS] [--announce ROOM=HOST:PORT ...] [ROOM]", argv[0]);
            Lobby_Destroy(&lobby);
            return 0;
        } else if ((arg[0] == '-') || room) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Unexpected argument '%s'.", arg);
            bad_args = true;
            break;
        } else {
            room = arg;
        }
    }

    if (bad_args) {
        SDL_Log("USAGE: %s [--selftest] [--budget MS] [--announce ROOM=HOST:PORT ...] [ROOM]", argv[0]);
        Lobby_Destroy(&lobby);
        return 1;
    }

    if (!SDL_Init(selftest ? 0 : SDL_INIT_VIDEO)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_Init failed: %s", SDL_GetError());
        Lobby_Destroy(&lobby);
        return 1;
    }
    if (!NET_Init()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "NET_Init failed: %s", SDL_GetError());
        SDL_Quit();
        Lobby_Destroy(&lobby);
        return 1;
    }

    int rc;
    if (selftest) {
        rc = run_selftest();
    } else if (!room) {
        SDL_Log("USAGE: %s [--selftest] [--budget MS] [--announce ROOM=HOST:PORT ...] [ROOM]", argv[0]);
        rc = 1;
    } else {
        rc = run_interactive(&lobby, room, entry_timeout_ms);
    }

    NET_Quit();
    SDL_Quit();
    Lobby_Destroy(&lobby);
    return rc;
}
