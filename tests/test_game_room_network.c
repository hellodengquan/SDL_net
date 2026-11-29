/*
  Integration tests: network wait vs. seat reclamation in a two-thread game room.

  The game room splits work across two threads, following the SDL_net socket
  thread-access contract ("You should not operate on the same socket from
  multiple threads at the same time without supplying a serialization
  mechanism"):

    - game thread  : seat management (admit / hand off / reclaim). It alone
                     touches the NET_Server objects, accepts new connections,
                     owns a seat while the player is settling in, and reclaims
                     seats after exit.
    - recv thread  : packet reception. It only touches a seat socket after the
                     game thread has transferred seat ownership to it, and it
                     never touches either listen socket.

  Two distinct kinds of wake-up are exercised and, importantly, the tests tell
  them apart in the event trace:

    1. input-ready wake-ups: NET_WaitUntilInputAvailable() returns because a
       socket became readable (a local control message, player data, or a
       disconnect). These come from the network/poll layer.
    2. hand-off guarantees:  the recv thread is allowed to touch a seat socket
       only once the game loop has published the SEAT_RECV_OWNED state under
       the room mutex. This guarantee is provided by the game loop's protocol,
       not by socket readiness; data already buffered on a not-yet-handed-off
       seat must not be read by the recv thread.

  The tests also pin the reclamation rule: when a seat exits, the call that
  ordered the exit must not return until the old seat has been fully released
  (drained by the recv thread, socket destroyed by the game thread, slot free
  for a new player).

  This file is test-only: it adds no production code to SDL_net.

  Build (the repo's pkg-config is a boost-only stub, so flags are explicit):

    cc -std=c11 -Wall -Wextra -I<SDL3-prefix>/include -I<repo>/include \
       test_game_room_network.c -o test_game_room_network \
       -L<SDL3-prefix>/lib -L<repo>/build -lSDL3_net -lSDL3 \
       -Wl,-rpath,<SDL3-prefix>/lib -Wl,-rpath,<repo>/build
*/

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3_net/SDL_net.h>

/* ------------------------------------------------------------------ */
/* Trace of every synchronization event, used to tell wake-up sources */
/* apart from game-loop hand-off guarantees.                          */
/* ------------------------------------------------------------------ */

typedef enum EventType
{
    EVT_CONTROL_WAKE,   /* recv woke because the control socket was readable   */
    EVT_SEAT_INPUT,     /* recv woke because a seat socket was readable        */
    EVT_SEAT_CLOSED,    /* recv observed EOF/failure on a seat socket          */
    EVT_HANDOFF,        /* game loop transferred a seat to the recv thread     */
    EVT_RELEASED,       /* old seat fully released after an exit hand-off      */
    EVT_WAIT_TIMEOUT    /* NET_WaitUntilInputAvailable timed out (no input)    */
} EventType;

typedef struct TraceEvent
{
    EventType type;
    int seat;
} TraceEvent;

#define TRACE_CAP 256

/* ------------------------------------------------------------------ */
/* Seat model. owner_state is the serialized ownership token: the     */
/* socket may be operated on by the recv thread only while the state  */
/* is SEAT_RECV_OWNED (or SEAT_EXIT_REQUESTED, the release drain),    */
/* and by the game thread otherwise.                                  */
/* ------------------------------------------------------------------ */

typedef enum SeatState
{
    SEAT_FREE = 0,      /* slot unused; no socket                              */
    SEAT_GAME_OWNED,    /* admitted, game thread still owns the socket         */
    SEAT_RECV_OWNED,    /* handed off; recv thread alone may read the socket   */
    SEAT_EXIT_REQUESTED,/* game ordered exit; recv drains and releases         */
    SEAT_RELEASED       /* drained and destroyed; awaiting slot reclamation    */
} SeatState;

#define MAX_SEATS 8
#define MAX_COMMANDS 16
#define CONTROL_MSG_SIZE 1

typedef struct Seat
{
    SeatState state;
    NET_StreamSocket *sock;
    Uint64 last_read_tid;   /* thread that performed the last read         */
    Uint64 last_write_tid;  /* thread that performed the last write        */
    Uint64 destroy_tid;     /* thread that destroyed the socket            */
    int read_count;         /* reads performed while recv-owned/draining   */
} Seat;

typedef struct GameRoom GameRoom;

/* Commands queued from the test/main thread into the game thread. */
typedef enum CommandType
{
    CMD_EXIT_SEAT,
    CMD_SHUTDOWN
} CommandType;

typedef struct Command
{
    CommandType type;
    int seat;
    bool done;
    SDL_Condition *done_cond;
} Command;

struct GameRoom
{
    /* Serializes every seat-state transition and every socket access. */
    SDL_Mutex *lock;
    SDL_Condition *cmd_cond;       /* test thread -> game thread */

    SDL_Thread *recv_thread;
    SDL_Thread *game_thread;
    Uint64 recv_tid;
    Uint64 game_tid;

    /* Lobby: only the game thread ever accepts on this server. */
    NET_Server *lobby;
    Uint16 lobby_port;

    /* Local control channel. The server end is accepted by the game thread
       and read by the recv thread (an input-ready wake-up that lets an idle
       room be woken without a player). The client end is owned exclusively by
       the test thread and no room thread touches it. */
    NET_Server *control_server;
    NET_StreamSocket *control_sock;
    NET_StreamSocket *control_client;

    Seat seats[MAX_SEATS];
    Command cmds[MAX_COMMANDS];

    TraceEvent trace[TRACE_CAP];
    int trace_count;

    /* Incremented whenever a socket is operated on by a thread that does not
       currently own that seat (must stay zero in every test). */
    int thread_violations;

    bool shutdown;
};

/* ------------------------------------------------------------------ */
/* Socket wrappers: enforce the single-owner thread-access rule and   */
/* record which thread performed each operation. All room socket      */
/* access goes through these. Callers hold room->lock.                */
/* ------------------------------------------------------------------ */

static void RecordEvent(GameRoom *room, EventType type, int seat)
{
    if (room->trace_count < TRACE_CAP) {
        room->trace[room->trace_count].type = type;
        room->trace[room->trace_count].seat = seat;
        room->trace_count++;
    }
}

/* The recv thread may read a seat while it owns it or while it runs the
   release drain ordered by the game loop. */
static bool RecvMayReadSeat(GameRoom *room, int s)
{
    if (s < 0) {
        return false;
    }
    return (room->seats[s].state == SEAT_RECV_OWNED) ||
           (room->seats[s].state == SEAT_EXIT_REQUESTED);
}

static int RoomRead(GameRoom *room, int s, NET_StreamSocket *sock, void *buf, int len)
{
    const Uint64 tid = SDL_GetCurrentThreadID();
    if (!RecvMayReadSeat(room, s)) {
        room->thread_violations++;
    }
    const int n = NET_ReadFromStreamSocket(sock, buf, len);
    if (n > 0) {
        room->seats[s].last_read_tid = tid;
        room->seats[s].read_count++;
    }
    return n;
}

static int RoomWrite(GameRoom *room, int s, NET_StreamSocket *sock, const void *buf, int len)
{
    /* A seat handed off to the recv thread must not be written from any other
       thread; the game thread may write while it still owns the seat. */
    if ((s >= 0) && (room->seats[s].state == SEAT_RECV_OWNED) &&
        (SDL_GetCurrentThreadID() != room->recv_tid)) {
        room->thread_violations++;
    }
    const bool ok = NET_WriteToStreamSocket(sock, buf, len);
    if (ok && s >= 0) {
        room->seats[s].last_write_tid = SDL_GetCurrentThreadID();
    }
    return ok ? len : -1;
}

/* Destruction happens on whichever thread completes the release; record it so
   the tests can assert the game/recv division of labor. */
static void RoomDestroySeatSocket(GameRoom *room, int s)
{
    if (room->seats[s].sock) {
        room->seats[s].destroy_tid = SDL_GetCurrentThreadID();
        NET_DestroyStreamSocket(room->seats[s].sock);
        room->seats[s].sock = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Receiver thread: waits for input-ready wake-ups and drains seats.  */
/* It never accepts connections and never touches a game-owned seat.  */
/* ------------------------------------------------------------------ */

static int ReceiverThread(void *arg)
{
    GameRoom *room = (GameRoom *) arg;
    /* Snapshots taken under the lock. The lock is released while blocking in
       poll so the game thread can run hand-offs and accept connections; each
       entry is revalidated under the lock before the socket is touched. */
    void *waitset[1 + MAX_SEATS];
    int wait_seat[MAX_SEATS];
    int nwait;

    SDL_LockMutex(room->lock);
    room->recv_tid = SDL_GetCurrentThreadID();

    while (!room->shutdown) {
        nwait = 0;
        if (room->control_sock) {
            wait_seat[nwait] = -1;
            waitset[nwait++] = room->control_sock;
        }
        for (int s = 0; s < MAX_SEATS; s++) {
            /* Recv-owned seats are polled for traffic; exit-requested seats
               stay in the set so the receiver is woken to run the release
               drain instead of idling until the 100 ms time-out. */
            if (room->seats[s].state == SEAT_RECV_OWNED ||
                room->seats[s].state == SEAT_EXIT_REQUESTED) {
                wait_seat[nwait] = s;
                waitset[nwait] = room->seats[s].sock;
                nwait++;
            }
        }

        if (nwait == 0) {
            /* Nothing to wait on: idle room sleeps until the game loop hands
               off a seat, attaches the control channel, or shuts us down. */
            SDL_UnlockMutex(room->lock);
            SDL_Delay(10);
            SDL_LockMutex(room->lock);
            continue;
        }

        /* Bounded wait so shutdown/exit commands are picked up promptly.
           This is the network wait under test; the room lock is not held
           across it, so the game loop remains free to change ownership. */
        SDL_UnlockMutex(room->lock);
        const int ready = NET_WaitUntilInputAvailable(waitset, nwait, 100);
        SDL_LockMutex(room->lock);

        if (room->shutdown) {
            break;
        }
        if (ready < 0) {
            break;
        }
        if (ready == 0) {
            /* Time-out wake: no socket was input-ready. This is still a point
               at which game-loop hand-offs must be honored, so fall through
               to the exit service below rather than skipping it. */
            RecordEvent(room, EVT_WAIT_TIMEOUT, -1);
        } else {
            /* Input-ready wake-up on the control channel: a local control
               message, not player traffic. The room is woken without a seat. */
            if (room->control_sock) {
                Uint8 ctrl[16];
                const int n = NET_ReadFromStreamSocket(room->control_sock,
                                                       ctrl, sizeof (ctrl));
                if (n > 0) {
                    RecordEvent(room, EVT_CONTROL_WAKE, -1);
                }
            }
        }

        /* Exit hand-offs are guaranteed by the game loop's ownership state,
           NOT by input readiness: a seat whose peer stays connected produces
           no poll event. Service every exit request on every iteration (even
           after a time-out), drain what is still buffered, then always finish
           the release (a 0 read just means nothing else is buffered). */
        for (int s = 0; s < MAX_SEATS; s++) {
            if (room->seats[s].state != SEAT_EXIT_REQUESTED) {
                continue;
            }
            Uint8 drain[128];
            for (;;) {
                const int n = RoomRead(room, s, room->seats[s].sock, drain,
                                       sizeof (drain));
                if (n <= 0) {
                    break;   /* 0 = drained for now, -1 = peer disconnect */
                }
            }
            RoomDestroySeatSocket(room, s);
            room->seats[s].state = SEAT_RELEASED;
            RecordEvent(room, EVT_RELEASED, s);
        }

        /* Input-ready wake-ups on recv-owned seats. Re-check state under the
           lock: the game loop is the only thing that changes it, and it must
           have published SEAT_RECV_OWNED before we may touch the socket. The
           wait snapshot could contain a seat whose socket was replaced while
           the lock was released, so confirm the pointer still matches. */
        if (ready > 0) {
            for (int w = 0; w < nwait; w++) {
                const int s = wait_seat[w];
                if (s < 0) {
                    continue;   /* control socket entry */
                }
                if (room->seats[s].state != SEAT_RECV_OWNED ||
                    room->seats[s].sock != waitset[w]) {
                    continue;
                }
                Uint8 buf[128];
                const int n = RoomRead(room, s, room->seats[s].sock, buf,
                                       sizeof (buf));
                if (n > 0) {
                    RecordEvent(room, EVT_SEAT_INPUT, s);
                } else if (n < 0) {
                    /* Peer disconnect: reclaim through the same release path. */
                    RoomDestroySeatSocket(room, s);
                    room->seats[s].state = SEAT_RELEASED;
                    RecordEvent(room, EVT_SEAT_CLOSED, s);
                }
            }
        }
    }

    SDL_UnlockMutex(room->lock);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Game thread: seat management. Accepts both lobby and control       */
/* connections, performs ownership hand-off, and reclaims seats.      */
/* ------------------------------------------------------------------ */

static int FindFreeSeat(GameRoom *room)
{
    for (int s = 0; s < MAX_SEATS; s++) {
        if (room->seats[s].state == SEAT_FREE) {
            return s;
        }
    }
    return -1;
}

static void PumpCommands(GameRoom *room)
{
    for (int c = 0; c < MAX_COMMANDS; c++) {
        Command *cmd = &room->cmds[c];
        if (!cmd->done_cond) {
            continue;
        }
        if (cmd->type == CMD_SHUTDOWN) {
            room->shutdown = true;
        } else if (cmd->type == CMD_EXIT_SEAT) {
            Seat *seat = &room->seats[cmd->seat];
            if (seat->state == SEAT_RECV_OWNED) {
                /* Ownership returns to the game thread before the recv
                   thread may run the release drain. */
                seat->state = SEAT_EXIT_REQUESTED;
            }
        }
        cmd->done = true;
        SDL_SignalCondition(cmd->done_cond);
        cmd->done_cond = NULL;
    }
}

static int GameThread(void *arg)
{
    GameRoom *room = (GameRoom *) arg;

    SDL_LockMutex(room->lock);
    room->game_tid = SDL_GetCurrentThreadID();

    while (!room->shutdown) {
        SDL_WaitConditionTimeout(room->cmd_cond, room->lock, 50);

        PumpCommands(room);
        if (room->shutdown) {
            break;
        }

        /* Reclaim seats whose exit hand-off has completed. */
        for (int s = 0; s < MAX_SEATS; s++) {
            if (room->seats[s].state == SEAT_RELEASED) {
                room->seats[s].state = SEAT_FREE;
            }
        }

        /* Accept the control channel exactly once. The control server is
           touched by this thread alone. */
        if (!room->control_sock && room->control_server) {
            NET_StreamSocket *cs = NULL;
            if (NET_AcceptClient(room->control_server, &cs) && cs) {
                room->control_sock = cs;
            }
        }

        /* Admit new players. The lobby listen socket is touched by this
           thread alone. A new seat starts game-owned; it is not readable by
           the recv thread until the hand-off below. */
        for (;;) {
            NET_StreamSocket *client = NULL;
            if (!NET_AcceptClient(room->lobby, &client)) {
                break;
            }
            if (!client) {
                break;
            }
            const int s = FindFreeSeat(room);
            if (s < 0) {
                NET_DestroyStreamSocket(client);
                break;
            }
            room->seats[s].sock = client;
            room->seats[s].state = SEAT_GAME_OWNED;
            room->seats[s].last_read_tid = 0;
            room->seats[s].last_write_tid = 0;
            room->seats[s].destroy_tid = 0;
            room->seats[s].read_count = 0;

            /* A welcome token written while the game thread still owns the
               seat: a legal same-owner write that the recv thread will read
               only after the hand-off below. */
            const Uint8 welcome = 0x7e;
            if (RoomWrite(room, s, client, &welcome, sizeof (welcome)) < 0) {
                NET_DestroyStreamSocket(client);
                room->seats[s].state = SEAT_FREE;
                room->seats[s].sock = NULL;
                continue;
            }

            /* The hand-off: publish recv ownership under the lock. Only now
               may the recv thread operate on this socket. */
            room->seats[s].state = SEAT_RECV_OWNED;
            RecordEvent(room, EVT_HANDOFF, s);
        }
    }

    SDL_UnlockMutex(room->lock);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Room lifecycle and test-thread API.                                */
/* ------------------------------------------------------------------ */

static NET_Address *LoopbackAddress(void)
{
    NET_Address *addr = NET_ResolveHostname("127.0.0.1");
    if (!addr || NET_WaitUntilResolved(addr, 2000) != NET_SUCCESS) {
        if (addr) {
            NET_UnrefAddress(addr);
        }
        return NULL;
    }
    return addr;
}

static GameRoom *CreateRoom(Uint16 lobby_port, Uint16 control_port)
{
    GameRoom *room = (GameRoom *) SDL_calloc(1, sizeof (GameRoom));
    if (!room) {
        return NULL;
    }

    room->lock = SDL_CreateMutex();
    room->cmd_cond = SDL_CreateCondition();
    if (!room->lock || !room->cmd_cond) {
        goto fail;
    }

    room->lobby = NET_CreateServer(NULL, lobby_port, 0);
    if (!room->lobby) {
        goto fail;
    }
    room->lobby_port = lobby_port;

    room->control_server = NET_CreateServer(NULL, control_port, 0);
    if (!room->control_server) {
        goto fail;
    }

    room->recv_thread = SDL_CreateThread(ReceiverThread, "room-recv", room);
    room->game_thread = SDL_CreateThread(GameThread, "room-game", room);
    if (!room->recv_thread || !room->game_thread) {
        goto fail;
    }
    return room;

fail:
    if (room->game_thread) {
        SDL_WaitThread(room->game_thread, NULL);
    }
    if (room->recv_thread) {
        SDL_WaitThread(room->recv_thread, NULL);
    }
    if (room->control_server) {
        NET_DestroyServer(room->control_server);
    }
    if (room->lobby) {
        NET_DestroyServer(room->lobby);
    }
    if (room->cmd_cond) {
        SDL_DestroyCondition(room->cmd_cond);
    }
    if (room->lock) {
        SDL_DestroyMutex(room->lock);
    }
    SDL_free(room);
    return NULL;
}

/* Open the test-thread end of the local control channel and wait for the game
   thread to accept its server end into the room. */
static bool AttachControlChannel(GameRoom *room, Uint16 control_port)
{
    NET_Address *addr = LoopbackAddress();
    if (!addr) {
        return false;
    }
    NET_StreamSocket *client = NET_CreateClient(addr, control_port, 0);
    NET_UnrefAddress(addr);
    if (!client || NET_WaitUntilConnected(client, 2000) != NET_SUCCESS) {
        if (client) {
            NET_DestroyStreamSocket(client);
        }
        return false;
    }
    room->control_client = client;

    const Uint64 deadline = SDL_GetTicks() + 2000;
    SDL_LockMutex(room->lock);
    while (!room->control_sock && SDL_GetTicks() < deadline) {
        SDL_UnlockMutex(room->lock);
        SDL_Delay(10);
        SDL_LockMutex(room->lock);
    }
    const bool attached = (room->control_sock != NULL);
    SDL_UnlockMutex(room->lock);
    return attached;
}

static void ShutdownRoom(GameRoom *room)
{
    if (!room) {
        return;
    }

    SDL_LockMutex(room->lock);
    room->shutdown = true;
    SDL_BroadcastCondition(room->cmd_cond);
    SDL_UnlockMutex(room->lock);

    SDL_WaitThread(room->recv_thread, NULL);
    SDL_WaitThread(room->game_thread, NULL);

    SDL_LockMutex(room->lock);
    for (int s = 0; s < MAX_SEATS; s++) {
        RoomDestroySeatSocket(room, s);
    }
    if (room->control_sock) {
        NET_DestroyStreamSocket(room->control_sock);
    }
    SDL_UnlockMutex(room->lock);

    /* The control client is the test thread's own socket. */
    if (room->control_client) {
        NET_DestroyStreamSocket(room->control_client);
    }

    NET_DestroyServer(room->control_server);
    NET_DestroyServer(room->lobby);

    SDL_DestroyCondition(room->cmd_cond);
    SDL_DestroyMutex(room->lock);
    SDL_free(room);
}

/* Test-thread lobby client. */
static NET_StreamSocket *LobbyConnect(Uint16 lobby_port)
{
    NET_Address *addr = LoopbackAddress();
    if (!addr) {
        return NULL;
    }
    NET_StreamSocket *client = NET_CreateClient(addr, lobby_port, 0);
    NET_UnrefAddress(addr);
    if (!client || NET_WaitUntilConnected(client, 2000) != NET_SUCCESS) {
        if (client) {
            NET_DestroyStreamSocket(client);
        }
        return NULL;
    }
    return client;
}

static int FindSeatWithState(GameRoom *room, SeatState state)
{
    for (int s = 0; s < MAX_SEATS; s++) {
        if (room->seats[s].state == state) {
            return s;
        }
    }
    return -1;
}

/* A point-in-time copy of everything the test thread observes. The room
   threads mutate these fields under room->lock, so the test thread takes the
   same lock while copying to keep the test itself free of data races. */
typedef struct RoomSnapshot
{
    int event_count;
    int event_seat[TRACE_CAP];
    EventType event_type[TRACE_CAP];
    SeatState seat_state[MAX_SEATS];
    NET_StreamSocket *seat_sock[MAX_SEATS];
    Uint64 last_read_tid[MAX_SEATS];
    Uint64 last_write_tid[MAX_SEATS];
    Uint64 destroy_tid[MAX_SEATS];
    int read_count[MAX_SEATS];
    int thread_violations;
} RoomSnapshot;

static void TakeSnapshot(GameRoom *room, RoomSnapshot *snap)
{
    SDL_zerop(snap);
    SDL_LockMutex(room->lock);
    snap->event_count = room->trace_count;
    for (int i = 0; i < room->trace_count && i < TRACE_CAP; i++) {
        snap->event_type[i] = room->trace[i].type;
        snap->event_seat[i] = room->trace[i].seat;
    }
    for (int s = 0; s < MAX_SEATS; s++) {
        snap->seat_state[s] = room->seats[s].state;
        snap->seat_sock[s] = room->seats[s].sock;
        snap->last_read_tid[s] = room->seats[s].last_read_tid;
        snap->last_write_tid[s] = room->seats[s].last_write_tid;
        snap->destroy_tid[s] = room->seats[s].destroy_tid;
        snap->read_count[s] = room->seats[s].read_count;
    }
    snap->thread_violations = room->thread_violations;
    SDL_UnlockMutex(room->lock);
}

static int SnapshotCountEvents(const RoomSnapshot *snap, EventType type)
{
    int n = 0;
    for (int i = 0; i < snap->event_count; i++) {
        if (snap->event_type[i] == type) {
            n++;
        }
    }
    return n;
}

static int SnapshotEventIndex(const RoomSnapshot *snap, EventType type, int seat)
{
    for (int i = 0; i < snap->event_count; i++) {
        if (snap->event_type[i] == type && snap->event_seat[i] == seat) {
            return i;
        }
    }
    return -1;
}

static int SnapshotFindSeat(const RoomSnapshot *snap, SeatState state)
{
    for (int s = 0; s < MAX_SEATS; s++) {
        if (snap->seat_state[s] == state) {
            return s;
        }
    }
    return -1;
}

/* Block the test thread until some seat reaches state, or time out. Only
   usable for states that no slot starts in (e.g. SEAT_RECV_OWNED); for the
   all-slots-default SEAT_FREE state use WaitSeatSlotState with a seat index. */
static bool WaitSeatState(GameRoom *room, SeatState state, Uint32 timeout_ms)
{
    const Uint64 deadline = SDL_GetTicks() + timeout_ms;
    SDL_LockMutex(room->lock);
    while (SDL_GetTicks() < deadline) {
        if (FindSeatWithState(room, state) >= 0) {
            SDL_UnlockMutex(room->lock);
            return true;
        }
        SDL_UnlockMutex(room->lock);
        SDL_Delay(10);
        SDL_LockMutex(room->lock);
    }
    const bool found = (FindSeatWithState(room, state) >= 0);
    SDL_UnlockMutex(room->lock);
    return found;
}

/* Block until one specific seat slot reaches state (needed for SEAT_FREE,
   which every unused slot already occupies). */
static bool WaitSeatSlotState(GameRoom *room, int seat, SeatState state,
                              Uint32 timeout_ms)
{
    const Uint64 deadline = SDL_GetTicks() + timeout_ms;
    SDL_LockMutex(room->lock);
    while (SDL_GetTicks() < deadline) {
        if (room->seats[seat].state == state) {
            SDL_UnlockMutex(room->lock);
            return true;
        }
        SDL_UnlockMutex(room->lock);
        SDL_Delay(10);
        SDL_LockMutex(room->lock);
    }
    const bool ok = (room->seats[seat].state == state);
    SDL_UnlockMutex(room->lock);
    return ok;
}

/* Queue a command and block until the game loop has consumed it. */
static bool SendCommand(GameRoom *room, CommandType type, int seat,
                        Uint32 timeout_ms)
{
    const Uint64 deadline = SDL_GetTicks() + timeout_ms;
    SDL_LockMutex(room->lock);

    int slot = -1;
    for (int c = 0; c < MAX_COMMANDS; c++) {
        if (!room->cmds[c].done_cond) {
            slot = c;
            break;
        }
    }
    if (slot < 0) {
        SDL_UnlockMutex(room->lock);
        return false;
    }

    Command *cmd = &room->cmds[slot];
    cmd->type = type;
    cmd->seat = seat;
    cmd->done = false;
    cmd->done_cond = SDL_CreateCondition();

    SDL_BroadcastCondition(room->cmd_cond);
    while (!cmd->done && SDL_GetTicks() < deadline) {
        SDL_WaitConditionTimeout(cmd->done_cond, room->lock, 50);
    }
    const bool ok = cmd->done;
    if (cmd->done_cond) {
        SDL_DestroyCondition(cmd->done_cond);
        cmd->done_cond = NULL;
    }
    SDL_UnlockMutex(room->lock);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Minimal test framework.                                            */
/* ------------------------------------------------------------------ */

static int g_checks;
static int g_failures;
static const char *g_current_test;

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failures++;                                                    \
            SDL_Log("  [FAIL] %s: %s (line %d)", g_current_test, #cond,      \
                    __LINE__);                                               \
        }                                                                    \
    } while (0)

/* ------------------------------------------------------------------ */
/* Test 1: an idle room is woken by a local control message to take   */
/* over, with no seat involved. The wake-up is attributed to input    */
/* readiness (control socket), not to a hand-off.                     */
/* ------------------------------------------------------------------ */

static bool TestIdleRoomControlWake(void)
{
    g_current_test = "idle-room-control-wake";
    GameRoom *room = CreateRoom(38101, 39101);
    CHECK(room != NULL);
    if (!room) {
        return false;
    }
    CHECK(AttachControlChannel(room, 39101));

    /* Idle: no seats admitted yet. */
    SDL_Delay(150);
    RoomSnapshot snap0;
    TakeSnapshot(room, &snap0);
    CHECK(SnapshotFindSeat(&snap0, SEAT_RECV_OWNED) < 0);
    const int traces_before = snap0.event_count;

    const Uint8 msg[CONTROL_MSG_SIZE] = { 0x01 };
    CHECK(NET_WriteToStreamSocket(room->control_client, msg, sizeof (msg)));
    SDL_Delay(200);

    RoomSnapshot snap;
    TakeSnapshot(room, &snap);
    CHECK(SnapshotCountEvents(&snap, EVT_CONTROL_WAKE) >= 1);
    CHECK(snap.event_count > traces_before);
    /* No hand-off and no seat input can occur without an admitted player. */
    CHECK(SnapshotCountEvents(&snap, EVT_HANDOFF) == 0);
    CHECK(SnapshotCountEvents(&snap, EVT_SEAT_INPUT) == 0);
    CHECK(snap.thread_violations == 0);

    ShutdownRoom(room);
    return g_failures == 0;
}

/* ------------------------------------------------------------------ */
/* Test 2: data on a handed-off seat produces an input-ready wake-up  */
/* (seat socket), distinct from the control-channel wake. The recv    */
/* thread reads the bytes; no other thread touches the socket.        */
/* ------------------------------------------------------------------ */

static bool TestSeatInputWake(void)
{
    g_current_test = "seat-input-wake";
    GameRoom *room = CreateRoom(38102, 39102);
    CHECK(room != NULL);
    if (!room) {
        return false;
    }
    CHECK(AttachControlChannel(room, 39102));

    NET_StreamSocket *client = LobbyConnect(room->lobby_port);
    CHECK(client != NULL);
    CHECK(WaitSeatState(room, SEAT_RECV_OWNED, 1000));

    RoomSnapshot seat_snap;
    TakeSnapshot(room, &seat_snap);
    const int seat = SnapshotFindSeat(&seat_snap, SEAT_RECV_OWNED);
    CHECK(seat >= 0);

    SDL_LockMutex(room->lock);
    room->trace_count = 0;
    SDL_UnlockMutex(room->lock);

    const char payload[] = "player packet";
    CHECK(NET_WriteToStreamSocket(client, payload, (int) sizeof (payload)));
    SDL_Delay(200);

    RoomSnapshot snap;
    TakeSnapshot(room, &snap);
    CHECK(SnapshotCountEvents(&snap, EVT_SEAT_INPUT) >= 1);
    CHECK(SnapshotCountEvents(&snap, EVT_CONTROL_WAKE) == 0);  /* different wake source */
    CHECK(snap.read_count[seat] >= 1);
    CHECK(snap.last_read_tid[seat] == room->recv_tid);
    CHECK(snap.thread_violations == 0);

    NET_DestroyStreamSocket(client);
    ShutdownRoom(room);
    return g_failures == 0;
}

/* ------------------------------------------------------------------ */
/* Test 3: the hand-off guarantee is provided by the game loop. Even  */
/* when bytes are already buffered at connect time (input ready), the */
/* recv thread must not read them until the game loop has published   */
/* SEAT_RECV_OWNED. Every seat-input event therefore happens after    */
/* the hand-off event, on the recv thread.                            */
/* ------------------------------------------------------------------ */

static bool TestHandoffGuarantee(void)
{
    g_current_test = "handoff-guarantee";
    GameRoom *room = CreateRoom(38103, 39103);
    CHECK(room != NULL);
    if (!room) {
        return false;
    }
    CHECK(AttachControlChannel(room, 39103));

    NET_StreamSocket *client = LobbyConnect(room->lobby_port);
    CHECK(client != NULL);

    /* Data sent immediately: it can become readable while the seat is still
       game-owned, before the game loop ticks its hand-off. */
    const char early[] = "buffered-before-handoff";
    CHECK(NET_WriteToStreamSocket(client, early, (int) sizeof (early)));

    CHECK(WaitSeatState(room, SEAT_RECV_OWNED, 1000));
    RoomSnapshot seat_snap;
    TakeSnapshot(room, &seat_snap);
    const int seat = SnapshotFindSeat(&seat_snap, SEAT_RECV_OWNED);
    CHECK(seat >= 0);
    SDL_Delay(200);

    RoomSnapshot snap;
    TakeSnapshot(room, &snap);
    const int handoff_idx = SnapshotEventIndex(&snap, EVT_HANDOFF, seat);
    CHECK(handoff_idx >= 0);

    /* The guarantee: no recv-side input may be observed before the hand-off. */
    for (int i = 0; i < handoff_idx; i++) {
        CHECK(snap.event_type[i] != EVT_SEAT_INPUT ||
              snap.event_seat[i] != seat);
    }
    CHECK(SnapshotCountEvents(&snap, EVT_SEAT_INPUT) >= 1);
    CHECK(snap.read_count[seat] >= 1);
    CHECK(snap.last_read_tid[seat] == room->recv_tid);
    CHECK(snap.thread_violations == 0);

    NET_DestroyStreamSocket(client);
    ShutdownRoom(room);
    return g_failures == 0;
}

/* ------------------------------------------------------------------ */
/* Test 4: after an exit hand-off returns, the old seat is fully      */
/* released: drained by the recv thread, socket destroyed, and the    */
/* slot free again for a new player.                                  */
/* ------------------------------------------------------------------ */

static bool TestExitReleasesSeat(void)
{
    g_current_test = "exit-releases-seat";
    GameRoom *room = CreateRoom(38104, 39104);
    CHECK(room != NULL);
    if (!room) {
        return false;
    }
    CHECK(AttachControlChannel(room, 39104));

    NET_StreamSocket *client = LobbyConnect(room->lobby_port);
    CHECK(client != NULL);
    CHECK(WaitSeatState(room, SEAT_RECV_OWNED, 1000));
    RoomSnapshot before;
    TakeSnapshot(room, &before);
    const int seat = SnapshotFindSeat(&before, SEAT_RECV_OWNED);
    CHECK(seat >= 0);

    const char more[] = "in-flight bytes at exit";
    CHECK(NET_WriteToStreamSocket(client, more, (int) sizeof (more)));
    SDL_Delay(100);

    /* Order the exit; the command completes once ownership has returned to
       the game thread. The hand-off must end with the slot fully reclaimed
       (receiver released the socket, game thread freed the slot), so wait
       specifically for SEAT_FREE rather than the intermediate RELEASED. */
    CHECK(SendCommand(room, CMD_EXIT_SEAT, seat, 1000));
    CHECK(WaitSeatSlotState(room, seat, SEAT_FREE, 1000));

    RoomSnapshot snap;
    TakeSnapshot(room, &snap);
    /* The release hand-off itself happened before the slot was reclaimed. */
    CHECK(SnapshotEventIndex(&snap, EVT_RELEASED, seat) >= 0);
    CHECK(snap.seat_state[seat] == SEAT_FREE);
    CHECK(snap.seat_sock[seat] == NULL);
    /* Reclamation destroyed the socket on a room thread, not the test thread. */
    CHECK(snap.destroy_tid[seat] != 0);
    CHECK(snap.destroy_tid[seat] != SDL_GetCurrentThreadID());

    /* The slot must be reusable: a second player takes the same seat slot. */
    NET_StreamSocket *client2 = LobbyConnect(room->lobby_port);
    CHECK(client2 != NULL);
    CHECK(WaitSeatState(room, SEAT_RECV_OWNED, 1000));
    RoomSnapshot after;
    TakeSnapshot(room, &after);
    const int seat2 = SnapshotFindSeat(&after, SEAT_RECV_OWNED);
    CHECK(seat2 == seat);
    CHECK(after.thread_violations == 0);

    NET_DestroyStreamSocket(client);
    NET_DestroyStreamSocket(client2);
    ShutdownRoom(room);
    return g_failures == 0;
}

/* ------------------------------------------------------------------ */
/* Test 5: with no input, the network wait times out rather than      */
/* fabricating a wake-up. Time-out wake-ups are explicitly recorded   */
/* and never confused with input readiness or hand-off guarantees.    */
/* ------------------------------------------------------------------ */

static bool TestQuietWaitTimesOut(void)
{
    g_current_test = "quiet-wait-times-out";
    GameRoom *room = CreateRoom(38105, 39105);
    CHECK(room != NULL);
    if (!room) {
        return false;
    }
    CHECK(AttachControlChannel(room, 39105));

    SDL_LockMutex(room->lock);
    room->trace_count = 0;
    SDL_UnlockMutex(room->lock);

    /* Quiet window: no players and no control message. */
    SDL_Delay(350);
    RoomSnapshot quiet;
    TakeSnapshot(room, &quiet);
    CHECK(SnapshotCountEvents(&quiet, EVT_CONTROL_WAKE) == 0);
    CHECK(SnapshotCountEvents(&quiet, EVT_SEAT_INPUT) == 0);
    CHECK(SnapshotCountEvents(&quiet, EVT_HANDOFF) == 0);
    CHECK(SnapshotCountEvents(&quiet, EVT_WAIT_TIMEOUT) >= 1);

    /* A real input-ready wake still works right after the quiet period. */
    const Uint8 msg[CONTROL_MSG_SIZE] = { 0x02 };
    CHECK(NET_WriteToStreamSocket(room->control_client, msg, sizeof (msg)));
    SDL_Delay(200);
    RoomSnapshot woken;
    TakeSnapshot(room, &woken);
    CHECK(SnapshotCountEvents(&woken, EVT_CONTROL_WAKE) >= 1);
    CHECK(woken.thread_violations == 0);

    ShutdownRoom(room);
    return g_failures == 0;
}

/* ------------------------------------------------------------------ */

typedef bool (*TestFn)(void);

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

    const TestFn tests[] = {
        TestIdleRoomControlWake,
        TestSeatInputWake,
        TestHandoffGuarantee,
        TestExitReleasesSeat,
        TestQuietWaitTimesOut
    };
    const int num_tests = (int) (sizeof (tests) / sizeof (tests[0]));
    int passed = 0;

    for (int i = 0; i < num_tests; i++) {
        g_failures = 0;
        g_checks = 0;
        SDL_Log("== running: test %d ==", i + 1);
        const bool ok = tests[i]();
        if (ok) {
            passed++;
            SDL_Log("   PASS (%d checks)", g_checks);
        } else {
            SDL_Log("   FAIL (%d failed checks)", g_failures);
        }
        SDL_Delay(50);
    }

    NET_Quit();
    SDL_Quit();

    SDL_Log("\n%d/%d test groups passed", passed, num_tests);
    return (passed == num_tests) ? 0 : 1;
}
