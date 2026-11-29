/*
  Integration tests for SDL3_net datagram (UDP) send/receive.

  This models a LAN game lobby and the "room" seats that join it:

    * A room announces itself with a discovery datagram (in a real deployment
      this is a LAN broadcast; on the loopback interface used here it is a
      unicast datagram, because loopback has no broadcast address).
    * The lobby claims a room strictly from the source address and source port
      reported on the incoming NET_Datagram, never from anything in the
      payload. Two rooms running on the same host therefore have to be told
      apart by their distinct source ports.
    * After claiming a room the lobby answers with a unicast datagram sent
      back to that exact source address/port pair, so each reply lands on the
      seat that sent the announcement, even when several seats share a host.

  Everything runs over 127.0.0.1 so the suite needs no external network and
  is safe to run on a developer machine or a CI worker.
*/

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_test.h>
#include <SDL3_net/SDL_net.h>

/* How long to wait for a datagram that the test expects to arrive. Loopback
   delivery is effectively instantaneous, this only has to absorb scheduling
   jitter and the non-blocking receive polling loop. */
#define RECEIVE_TIMEOUT_MS 3000

/* A datagram that shows up after this long is considered "nothing arrived".
   Loopback delivery is sub-millisecond, so this only needs to outlast normal
   scheduling jitter; it stays short to keep the negative cases quick. */
#define ABSENCE_TIMEOUT_MS 500

/* Distinct lobby ports per test, so a re-run before a previous socket fully
   releases its port cannot make one test see another test's traffic. */
#define LOBBY_PORT_TWOROOMS     48001
#define LOBBY_PORT_REPLYROUTING 48002
#define LOBBY_PORT_SILENCE      48003
#define LOBBY_PORT_PAYLOAD      48004
#define LOBBY_PORT_BROADCAST    48005

/* Discovery ("find a room") and claim-reply message types. The first byte is
   the type tag, the second is the room index assigned by the sender. */
#define MSG_DISCOVERY 0x01
#define MSG_CLAIM     0x02
#define MSG_GAMESTATE 0x03

typedef struct DiscoveryMessage
{
    Uint8 type;
    Uint8 room_id;
    char room_name[14];
} DiscoveryMessage;

typedef struct ClaimMessage
{
    Uint8 type;
    Uint8 room_id;
    Uint16 assigned_seat; /* host byte order; the test protocol is explicit. */
} ClaimMessage;

/* A room seat as the lobby tracks it: the identity is the sender's source
   address/port pair, exactly as the lobby contract requires. */
typedef struct ClaimedRoom
{
    NET_Address *address; /* ref-counted; owned by this struct. */
    Uint16 port;
    Uint8 room_id;
    Uint16 assigned_seat;
    bool claimed;
} ClaimedRoom;

/* Repeatedly poll a non-blocking datagram socket until a packet arrives or
   the timeout elapses. Returns the received datagram (caller destroys it),
   or NULL on timeout. Fails the current test on a socket error. */
static NET_Datagram *ReceiveDatagramWithTimeout(NET_DatagramSocket *sock, Uint32 timeout_ms)
{
    const Uint64 deadline = SDL_GetTicks() + timeout_ms;
    do {
        NET_Datagram *dgram = NULL;
        if (!NET_ReceiveDatagram(sock, &dgram)) {
            SDLTest_AssertCheck(false, "NET_ReceiveDatagram failed: %s", SDL_GetError());
            return NULL;
        }
        if (dgram != NULL) {
            return dgram;
        }
        SDL_Delay(5);
    } while (SDL_GetTicks() < deadline);
    return NULL;
}

/* Drain every datagram currently queued on a socket, returning how many were
   discarded. Used to prove that no stray traffic reaches a seat. */
static int DrainDatagrams(NET_DatagramSocket *sock)
{
    int count = 0;
    for (;;) {
        NET_Datagram *dgram = NULL;
        if (!NET_ReceiveDatagram(sock, &dgram)) {
            break;
        }
        if (dgram == NULL) {
            break;
        }
        count++;
        NET_DestroyDatagram(dgram);
    }
    return count;
}

/* Resolve the loopback address used by every test. Returns a referenced
   NET_Address (caller unrefs) or NULL after failing the test. */
static NET_Address *ResolveLoopback(void)
{
    NET_Address *address = NET_ResolveHostname("127.0.0.1");
    if (!SDLTest_AssertCheck(address != NULL, "NET_ResolveHostname(\"127.0.0.1\") returned an address")) {
        return NULL;
    }
    if (NET_WaitUntilResolved(address, RECEIVE_TIMEOUT_MS) != NET_SUCCESS) {
        SDLTest_AssertCheck(false, "loopback address never resolved: %s", SDL_GetError());
        NET_UnrefAddress(address);
        return NULL;
    }
    return address;
}

/* Create a datagram socket bound to loopback. Pass port 0 for an ephemeral
   port (a room seat), a fixed port for the lobby. Fails the test on error. */
static NET_DatagramSocket *CreateLoopbackSocket(NET_Address *loopback, Uint16 port)
{
    NET_DatagramSocket *sock = NET_CreateDatagramSocket(loopback, port, 0);
    SDLTest_AssertCheck(sock != NULL, "created datagram socket on port %u: %s",
                        (unsigned)port, sock ? "ok" : SDL_GetError());
    return sock;
}

/* The lobby's claim rule: find the room previously registered for this exact
   source address/port pair. Addresses compare with NET_CompareAddresses; the
   port is compared explicitly because the port lives outside NET_Address. */
static ClaimedRoom *LobbyFindRoom(ClaimedRoom *rooms, int num_rooms,
                                  const NET_Address *source_address, Uint16 source_port)
{
    for (int i = 0; i < num_rooms; i++) {
        if (rooms[i].claimed &&
            (rooms[i].port == source_port) &&
            (NET_CompareAddresses(rooms[i].address, source_address) == 0)) {
            return &rooms[i];
        }
    }
    return NULL;
}

/*
 * Two rooms on the SAME host announce in a single game update cycle.
 *
 * The lobby must register both rooms from their source address/port pairs.
 * The source addresses are identical (both are 127.0.0.1); the source ports
 * are what disambiguate the two seats.
 */
static int TestTwoRoomsFromSameHostAreDistinguishable(void *arg)
{
    (void) arg;
    NET_Address *loopback = NULL;
    NET_DatagramSocket *lobby = NULL;
    NET_DatagramSocket *room_a = NULL;
    NET_DatagramSocket *room_b = NULL;
    NET_Datagram *datagram_a = NULL;
    NET_Datagram *datagram_b = NULL;
    int result = TEST_COMPLETED;

    loopback = ResolveLoopback();
    if (loopback == NULL) {
        return TEST_ABORTED;
    }

    lobby = CreateLoopbackSocket(loopback, LOBBY_PORT_TWOROOMS);
    room_a = CreateLoopbackSocket(loopback, 0);
    room_b = CreateLoopbackSocket(loopback, 0);
    if (!lobby || !room_a || !room_b) {
        result = TEST_ABORTED;
        goto done;
    }

    /* Both discovery datagrams are sent before either is processed: one game
       update cycle, two room announcements from the same machine. */
    DiscoveryMessage discovery_a = { MSG_DISCOVERY, 1, "room-A" };
    DiscoveryMessage discovery_b = { MSG_DISCOVERY, 2, "room-B" };
    SDLTest_AssertCheck(NET_SendDatagram(room_a, loopback, LOBBY_PORT_TWOROOMS,
                                         &discovery_a, (int) sizeof(discovery_a)),
                        "room A sent its discovery datagram");
    SDLTest_AssertCheck(NET_SendDatagram(room_b, loopback, LOBBY_PORT_TWOROOMS,
                                         &discovery_b, (int) sizeof(discovery_b)),
                        "room B sent its discovery datagram");

    datagram_a = ReceiveDatagramWithTimeout(lobby, RECEIVE_TIMEOUT_MS);
    datagram_b = ReceiveDatagramWithTimeout(lobby, RECEIVE_TIMEOUT_MS);
    if (!SDLTest_AssertCheck(datagram_a != NULL, "lobby received the first discovery datagram") ||
        !SDLTest_AssertCheck(datagram_b != NULL, "lobby received the second discovery datagram")) {
        goto done;
    }

    /* Both seats are on the same host: identical source address... */
    SDLTest_AssertCheck(NET_CompareAddresses(datagram_a->addr, datagram_b->addr) == 0,
                        "both discovery datagrams share one source host address");
    SDLTest_AssertPass("source address of both rooms: %s",
                       NET_GetAddressString(datagram_a->addr));

    /* ...but distinct source ports, which is what makes them two rooms. */
    SDLTest_AssertCheck(datagram_a->port != datagram_b->port,
                        "the two rooms are distinguishable by source port (%u vs %u)",
                        (unsigned) datagram_a->port, (unsigned) datagram_b->port);

    /* And each datagram carries its own payload intact. */
    const DiscoveryMessage *payload_a = (const DiscoveryMessage *) datagram_a->buf;
    const DiscoveryMessage *payload_b = (const DiscoveryMessage *) datagram_b->buf;
    SDLTest_AssertCheck(datagram_a->buflen == (int) sizeof(DiscoveryMessage) &&
                        payload_a->type == MSG_DISCOVERY && payload_a->room_id == 1,
                        "first discovery payload is intact (room_id=%u)",
                        datagram_a->buflen == (int) sizeof(DiscoveryMessage) ? payload_a->room_id : 0u);
    SDLTest_AssertCheck(datagram_b->buflen == (int) sizeof(DiscoveryMessage) &&
                        payload_b->type == MSG_DISCOVERY && payload_b->room_id == 2,
                        "second discovery payload is intact (room_id=%u)",
                        datagram_b->buflen == (int) sizeof(DiscoveryMessage) ? payload_b->room_id : 0u);

done:
    if (datagram_a) {
        NET_DestroyDatagram(datagram_a);
    }
    if (datagram_b) {
        NET_DestroyDatagram(datagram_b);
    }
    if (room_a) {
        NET_DestroyDatagramSocket(room_a);
    }
    if (room_b) {
        NET_DestroyDatagramSocket(room_b);
    }
    if (lobby) {
        NET_DestroyDatagramSocket(lobby);
    }
    if (loopback) {
        NET_UnrefAddress(loopback);
    }
    return result;
}

/*
 * The lobby claims rooms from source address/port and replies to each seat.
 *
 * This is the end-to-end contract: two same-host rooms announce in one cycle,
 * the lobby claims both from the datagram metadata, and each claim reply is
 * unicast back to the exact seat that originated the announcement.
 */
static int TestClaimRepliesReturnToOriginatingSeats(void *arg)
{
    (void) arg;
    NET_Address *loopback = NULL;
    NET_DatagramSocket *lobby = NULL;
    NET_DatagramSocket *room_a = NULL;
    NET_DatagramSocket *room_b = NULL;
    ClaimedRoom rooms[2];
    int num_claimed = 0;
    int result = TEST_COMPLETED;

    SDL_zerop(rooms);

    loopback = ResolveLoopback();
    if (loopback == NULL) {
        return TEST_ABORTED;
    }

    lobby = CreateLoopbackSocket(loopback, LOBBY_PORT_REPLYROUTING);
    room_a = CreateLoopbackSocket(loopback, 0);
    room_b = CreateLoopbackSocket(loopback, 0);
    if (!lobby || !room_a || !room_b) {
        result = TEST_ABORTED;
        goto done;
    }

    DiscoveryMessage discovery_a = { MSG_DISCOVERY, 1, "room-A" };
    DiscoveryMessage discovery_b = { MSG_DISCOVERY, 2, "room-B" };
    SDLTest_AssertCheck(NET_SendDatagram(room_a, loopback, LOBBY_PORT_REPLYROUTING,
                                         &discovery_a, (int) sizeof(discovery_a)),
                        "room A discovery sent");
    SDLTest_AssertCheck(NET_SendDatagram(room_b, loopback, LOBBY_PORT_REPLYROUTING,
                                         &discovery_b, (int) sizeof(discovery_b)),
                        "room B discovery sent");

    /* Lobby update: claim every incoming discovery from its source pair. */
    for (;;) {
        NET_Datagram *dgram = ReceiveDatagramWithTimeout(lobby, RECEIVE_TIMEOUT_MS);
        if (dgram == NULL) {
            break;
        }
        if (!SDLTest_AssertCheck(dgram->buflen == (int) sizeof(DiscoveryMessage) &&
                                 ((const DiscoveryMessage *) dgram->buf)->type == MSG_DISCOVERY,
                                 "lobby received a well-formed discovery datagram")) {
            NET_DestroyDatagram(dgram);
            continue;
        }
        if (!SDLTest_AssertCheck(num_claimed < 2, "lobby claims at most the two announced rooms")) {
            NET_DestroyDatagram(dgram);
            continue;
        }
        ClaimedRoom *room = &rooms[num_claimed++];
        room->address = NET_RefAddress(dgram->addr); /* keep the source pair past datagram destroy */
        room->port = dgram->port;
        room->room_id = ((const DiscoveryMessage *) dgram->buf)->room_id;
        room->assigned_seat = (Uint16) num_claimed;
        room->claimed = true;
        SDLTest_AssertPass("lobby claimed room %u from source %s:%u",
                           (unsigned) room->room_id,
                           NET_GetAddressString(room->address), (unsigned) room->port);
        NET_DestroyDatagram(dgram);
    }

    if (!SDLTest_AssertCheck(num_claimed == 2, "lobby claimed both rooms (got %d)", num_claimed)) {
        result = TEST_ABORTED;
        goto done;
    }
    SDLTest_AssertCheck(rooms[0].port != rooms[1].port,
                        "claimed rooms hold distinct source ports (%u vs %u)",
                        (unsigned) rooms[0].port, (unsigned) rooms[1].port);
    SDLTest_AssertCheck(NET_CompareAddresses(rooms[0].address, rooms[1].address) == 0,
                        "claimed rooms share one source host, split only by port");

    /* Same update cycle continues: one unicast claim reply per source pair. */
    for (int i = 0; i < num_claimed; i++) {
        ClaimMessage reply;
        reply.type = MSG_CLAIM;
        reply.room_id = rooms[i].room_id;
        reply.assigned_seat = rooms[i].assigned_seat;
        SDLTest_AssertCheck(NET_SendDatagram(lobby, rooms[i].address, rooms[i].port,
                                             &reply, (int) sizeof(reply)),
                            "lobby unicast claim reply to %s:%u",
                            NET_GetAddressString(rooms[i].address),
                            (unsigned) rooms[i].port);
    }

    /* Each seat must receive exactly its own reply, matched on room_id. */
    NET_Datagram *reply_a = ReceiveDatagramWithTimeout(room_a, RECEIVE_TIMEOUT_MS);
    NET_Datagram *reply_b = ReceiveDatagramWithTimeout(room_b, RECEIVE_TIMEOUT_MS);
    if (!SDLTest_AssertCheck(reply_a != NULL, "room A seat received a claim reply") ||
        !SDLTest_AssertCheck(reply_b != NULL, "room B seat received a claim reply")) {
        if (reply_a) {
            NET_DestroyDatagram(reply_a);
        }
        if (reply_b) {
            NET_DestroyDatagram(reply_b);
        }
        goto done;
    }

    const ClaimMessage *claim_a = (const ClaimMessage *) reply_a->buf;
    const ClaimMessage *claim_b = (const ClaimMessage *) reply_b->buf;
    SDLTest_AssertCheck(reply_a->buflen == (int) sizeof(ClaimMessage) &&
                        claim_a->type == MSG_CLAIM && claim_a->room_id == 1,
                        "room A seat got its own claim (room_id=%u, seat=%u)",
                        claim_a->room_id, (unsigned) claim_a->assigned_seat);
    SDLTest_AssertCheck(reply_b->buflen == (int) sizeof(ClaimMessage) &&
                        claim_b->type == MSG_CLAIM && claim_b->room_id == 2,
                        "room B seat got its own claim (room_id=%u, seat=%u)",
                        claim_b->room_id, (unsigned) claim_b->assigned_seat);

    /* The reply seen by each seat names the lobby as its source. */
    SDLTest_AssertCheck(reply_a->port == LOBBY_PORT_REPLYROUTING &&
                        reply_b->port == LOBBY_PORT_REPLYROUTING,
                        "both replies originate from the lobby port %u",
                        (unsigned) LOBBY_PORT_REPLYROUTING);

    /* A second lobby round addressed to one seat must not leak to the other. */
    ClaimMessage followup;
    followup.type = MSG_GAMESTATE;
    followup.room_id = rooms[1].room_id;
    followup.assigned_seat = rooms[1].assigned_seat;
    SDLTest_AssertCheck(NET_SendDatagram(lobby, rooms[1].address, rooms[1].port,
                                         &followup, (int) sizeof(followup)),
                        "lobby sent a follow-up only to room B's seat");

    NET_Datagram *leak = ReceiveDatagramWithTimeout(room_a, ABSENCE_TIMEOUT_MS);
    SDLTest_AssertCheck(leak == NULL, "room A seat received nothing addressed to room B");
    if (leak) {
        NET_DestroyDatagram(leak);
    }
    NET_Datagram *targeted = ReceiveDatagramWithTimeout(room_b, RECEIVE_TIMEOUT_MS);
    if (SDLTest_AssertCheck(targeted != NULL, "room B seat received the follow-up datagram")) {
        const ClaimMessage *follow = (const ClaimMessage *) targeted->buf;
        SDLTest_AssertCheck(targeted->buflen == (int) sizeof(ClaimMessage) &&
                            follow->type == MSG_GAMESTATE && follow->room_id == 2,
                            "follow-up payload reached room B intact");
        NET_DestroyDatagram(targeted);
    }

    NET_DestroyDatagram(reply_a);
    NET_DestroyDatagram(reply_b);

done:
    for (int i = 0; i < 2; i++) {
        if (rooms[i].address) {
            NET_UnrefAddress(rooms[i].address);
        }
    }
    if (room_a) {
        NET_DestroyDatagramSocket(room_a);
    }
    if (room_b) {
        NET_DestroyDatagramSocket(room_b);
    }
    if (lobby) {
        NET_DestroyDatagramSocket(lobby);
    }
    if (loopback) {
        NET_UnrefAddress(loopback);
    }
    return result;
}

/*
 * A lobby's claim table must reject datagrams from unknown source pairs.
 *
 * Sending to a port that nobody claimed must not create a room, and the real
 * claimed seat must not see traffic that was aimed at a different source
 * pair. This pins down that identity comes from source address/port, not the
 * message payload.
 */
static int TestUnknownSourcePairIsNotClaimed(void *arg)
{
    (void) arg;
    NET_Address *loopback = NULL;
    NET_DatagramSocket *lobby = NULL;
    NET_DatagramSocket *room = NULL;
    NET_DatagramSocket *stranger = NULL;
    ClaimedRoom known;
    int result = TEST_COMPLETED;

    SDL_zerop(&known);

    loopback = ResolveLoopback();
    if (loopback == NULL) {
        return TEST_ABORTED;
    }

    lobby = CreateLoopbackSocket(loopback, LOBBY_PORT_SILENCE);
    room = CreateLoopbackSocket(loopback, 0);
    stranger = CreateLoopbackSocket(loopback, 0);
    if (!lobby || !room || !stranger) {
        result = TEST_ABORTED;
        goto done;
    }

    /* One legitimate room announces and is claimed from its source pair. */
    DiscoveryMessage discovery = { MSG_DISCOVERY, 7, "lone-room" };
    SDLTest_AssertCheck(NET_SendDatagram(room, loopback, LOBBY_PORT_SILENCE,
                                         &discovery, (int) sizeof(discovery)),
                        "legitimate room discovery sent");
    NET_Datagram *incoming = ReceiveDatagramWithTimeout(lobby, RECEIVE_TIMEOUT_MS);
    if (!SDLTest_AssertCheck(incoming != NULL, "lobby received the legitimate discovery")) {
        goto done;
    }
    known.address = NET_RefAddress(incoming->addr);
    known.port = incoming->port;
    known.room_id = 7;
    known.assigned_seat = 1;
    known.claimed = true;
    NET_DestroyDatagram(incoming);

    /* The stranger forges the same room_id in its payload but sends from its
       own unregistered source pair. */
    DiscoveryMessage forged = { MSG_DISCOVERY, 7, "lone-room" };
    SDLTest_AssertCheck(NET_SendDatagram(stranger, loopback, LOBBY_PORT_SILENCE,
                                         &forged, (int) sizeof(forged)),
                        "stranger datagram sent");
    NET_Datagram *suspicious = ReceiveDatagramWithTimeout(lobby, RECEIVE_TIMEOUT_MS);
    if (!SDLTest_AssertCheck(suspicious != NULL, "lobby received the stranger's datagram")) {
        goto done;
    }
    ClaimedRoom *match = LobbyFindRoom(&known, 1, suspicious->addr, suspicious->port);
    SDLTest_AssertCheck(match == NULL,
                        "forged payload does not claim a room: source pair %s:%u is not registered",
                        NET_GetAddressString(suspicious->addr), (unsigned) suspicious->port);
    SDLTest_AssertCheck(suspicious->port != known.port,
                        "stranger's source port (%u) differs from the claimed seat's (%u)",
                        (unsigned) suspicious->port, (unsigned) known.port);
    NET_DestroyDatagram(suspicious);

    /* Replying only to the registered pair leaves the stranger's socket empty. */
    ClaimMessage reply;
    reply.type = MSG_CLAIM;
    reply.room_id = known.room_id;
    reply.assigned_seat = known.assigned_seat;
    SDLTest_AssertCheck(NET_SendDatagram(lobby, known.address, known.port,
                                         &reply, (int) sizeof(reply)),
                        "lobby replied only to the registered seat");

    NET_Datagram *stranger_got = ReceiveDatagramWithTimeout(stranger, ABSENCE_TIMEOUT_MS);
    SDLTest_AssertCheck(stranger_got == NULL, "unregistered source pair received no reply");
    if (stranger_got) {
        NET_DestroyDatagram(stranger_got);
    }
    NET_Datagram *room_got = ReceiveDatagramWithTimeout(room, RECEIVE_TIMEOUT_MS);
    if (SDLTest_AssertCheck(room_got != NULL, "registered seat still received its reply")) {
        const ClaimMessage *claim = (const ClaimMessage *) room_got->buf;
        SDLTest_AssertCheck(room_got->buflen == (int) sizeof(ClaimMessage) &&
                            claim->type == MSG_CLAIM && claim->room_id == 7,
                            "registered seat's reply payload is intact");
        NET_DestroyDatagram(room_got);
    }

done:
    if (known.address) {
        NET_UnrefAddress(known.address);
    }
    if (stranger) {
        NET_DestroyDatagramSocket(stranger);
    }
    if (room) {
        NET_DestroyDatagramSocket(room);
    }
    if (lobby) {
        NET_DestroyDatagramSocket(lobby);
    }
    if (loopback) {
        NET_UnrefAddress(loopback);
    }
    return result;
}

/*
 * Datagram boundaries and payload content survive the round trip.
 *
 * UDP preserves message framing: two separate sends must be two separate
 * receives, never coalesced, with byte-for-byte payloads and exact lengths.
 */
static int TestDatagramBoundariesAndPayloads(void *arg)
{
    (void) arg;
    NET_Address *loopback = NULL;
    NET_DatagramSocket *lobby = NULL;
    NET_DatagramSocket *room = NULL;
    int result = TEST_COMPLETED;

    loopback = ResolveLoopback();
    if (loopback == NULL) {
        return TEST_ABORTED;
    }

    lobby = CreateLoopbackSocket(loopback, LOBBY_PORT_PAYLOAD);
    room = CreateLoopbackSocket(loopback, 0);
    if (!lobby || !room) {
        result = TEST_ABORTED;
        goto done;
    }

    enum { FIRST_LEN = 16, SECOND_LEN = 128 };
    Uint8 first[FIRST_LEN];
    Uint8 second[SECOND_LEN];
    for (int i = 0; i < FIRST_LEN; i++) {
        first[i] = (Uint8) (i + 1);
    }
    for (int i = 0; i < SECOND_LEN; i++) {
        second[i] = (Uint8) ((i * 7) & 0xFF);
    }

    /* Two sends in one update cycle must remain two datagrams. */
    SDLTest_AssertCheck(NET_SendDatagram(room, loopback, LOBBY_PORT_PAYLOAD,
                                         first, (int) sizeof(first)),
                        "first payload sent");
    SDLTest_AssertCheck(NET_SendDatagram(room, loopback, LOBBY_PORT_PAYLOAD,
                                         second, (int) sizeof(second)),
                        "second payload sent");

    NET_Datagram *one = ReceiveDatagramWithTimeout(lobby, RECEIVE_TIMEOUT_MS);
    NET_Datagram *two = ReceiveDatagramWithTimeout(lobby, RECEIVE_TIMEOUT_MS);
    if (!SDLTest_AssertCheck(one != NULL && two != NULL, "lobby received both datagrams separately")) {
        if (one) {
            NET_DestroyDatagram(one);
        }
        if (two) {
            NET_DestroyDatagram(two);
        }
        goto done;
    }

    SDLTest_AssertCheck(one->buflen == FIRST_LEN, "first datagram kept its %d-byte boundary (got %d)",
                        FIRST_LEN, one->buflen);
    SDLTest_AssertCheck(two->buflen == SECOND_LEN, "second datagram kept its %d-byte boundary (got %d)",
                        SECOND_LEN, two->buflen);
    SDLTest_AssertCheck(SDL_memcmp(one->buf, first, FIRST_LEN) == 0,
                        "first datagram payload is byte-for-byte intact");
    SDLTest_AssertCheck(SDL_memcmp(two->buf, second, SECOND_LEN) == 0,
                        "second datagram payload is byte-for-byte intact");

    /* Same source pair on both packets: the lobby keeps talking to one seat. */
    SDLTest_AssertCheck(one->port == two->port &&
                        NET_CompareAddresses(one->addr, two->addr) == 0,
                        "both datagrams came from the same seat's source pair");

    /* Echo both payloads back; the room receives them as two packets again. */
    SDLTest_AssertCheck(NET_SendDatagram(lobby, one->addr, one->port,
                                         one->buf, one->buflen),
                        "lobby echoed first datagram");
    SDLTest_AssertCheck(NET_SendDatagram(lobby, two->addr, two->port,
                                         two->buf, two->buflen),
                        "lobby echoed second datagram");
    NET_Datagram *echo_one = ReceiveDatagramWithTimeout(room, RECEIVE_TIMEOUT_MS);
    NET_Datagram *echo_two = ReceiveDatagramWithTimeout(room, RECEIVE_TIMEOUT_MS);
    if (SDLTest_AssertCheck(echo_one != NULL && echo_two != NULL,
                            "room received both echoed datagrams separately")) {
        SDLTest_AssertCheck(echo_one->buflen == FIRST_LEN &&
                            SDL_memcmp(echo_one->buf, first, FIRST_LEN) == 0,
                            "echoed first payload round-trips intact");
        SDLTest_AssertCheck(echo_two->buflen == SECOND_LEN &&
                            SDL_memcmp(echo_two->buf, second, SECOND_LEN) == 0,
                            "echoed second payload round-trips intact");
        NET_DestroyDatagram(echo_one);
        NET_DestroyDatagram(echo_two);
    }

    /* Nothing else is queued: no phantom datagrams on either socket. */
    SDLTest_AssertCheck(DrainDatagrams(lobby) == 0, "lobby socket has no stray datagrams");
    SDLTest_AssertCheck(DrainDatagrams(room) == 0, "room socket has no stray datagrams");

    NET_DestroyDatagram(one);
    NET_DestroyDatagram(two);

done:
    if (room) {
        NET_DestroyDatagramSocket(room);
    }
    if (lobby) {
        NET_DestroyDatagramSocket(lobby);
    }
    if (loopback) {
        NET_UnrefAddress(loopback);
    }
    return result;
}

/*
 * Broadcast permission is a property of the socket.
 *
 * In a real deployment the room's discovery datagram is a LAN broadcast, so a
 * room socket must be created with NET_PROP_DATAGRAM_SOCKET_ALLOW_BROADCAST.
 * Loopback has no broadcast address, so this test pins down the API-level
 * contract instead of relying on LAN delivery: a socket created without the
 * property must refuse a broadcast (NULL destination) send, while an ordinary
 * unicast send on the same socket still succeeds and reaches its target.
 */
static int TestBroadcastRequiresBroadcastPermission(void *arg)
{
    (void) arg;
    NET_Address *loopback = NULL;
    NET_DatagramSocket *room = NULL;
    NET_DatagramSocket *lobby = NULL;
    int result = TEST_COMPLETED;

    loopback = ResolveLoopback();
    if (loopback == NULL) {
        return TEST_ABORTED;
    }

    /* Both sockets are created with props == 0, i.e. no broadcast opt-in. */
    room = CreateLoopbackSocket(loopback, 0);
    lobby = CreateLoopbackSocket(loopback, LOBBY_PORT_BROADCAST);
    if (!room || !lobby) {
        result = TEST_ABORTED;
        goto done;
    }

    /* A NULL destination means "broadcast". The socket never asked for that
       permission, so the library must reject the call. */
    const Uint8 announcement[] = { MSG_DISCOVERY, 0 };
    bool broadcast_attempt = NET_SendDatagram(room, NULL, LOBBY_PORT_BROADCAST,
                                              announcement, (int) sizeof(announcement));
    SDLTest_AssertCheck(!broadcast_attempt,
                        "broadcast send is refused without ALLOW_BROADCAST permission");
    SDLTest_AssertCheck(DrainDatagrams(lobby) == 0,
                        "the refused broadcast put nothing on the wire");

    /* The refusal must not have poisoned the socket: a normal unicast send to
       an explicit address/port still works and is delivered. */
    const Uint8 discovery[] = { MSG_DISCOVERY, 4 };
    SDLTest_AssertCheck(NET_SendDatagram(room, loopback, LOBBY_PORT_BROADCAST,
                                         discovery, (int) sizeof(discovery)),
                        "unicast send still works after the refused broadcast");
    NET_Datagram *received = ReceiveDatagramWithTimeout(lobby, RECEIVE_TIMEOUT_MS);
    if (SDLTest_AssertCheck(received != NULL, "lobby received the unicast discovery datagram")) {
        SDLTest_AssertCheck(received->buflen == (int) sizeof(discovery) &&
                            SDL_memcmp(received->buf, discovery, sizeof(discovery)) == 0,
                            "unicast payload arrived intact");
        NET_DestroyDatagram(received);
    }

done:
    if (lobby) {
        NET_DestroyDatagramSocket(lobby);
    }
    if (room) {
        NET_DestroyDatagramSocket(room);
    }
    if (loopback) {
        NET_UnrefAddress(loopback);
    }
    return result;
}

static const SDLTest_TestCaseReference datagramTestTwoRoomsSameHost = {
    TestTwoRoomsFromSameHostAreDistinguishable,
    "DatagramTwoRoomsFromSameHostAreDistinguishable",
    "Two same-host room announcements in one update cycle are distinguished by source port",
    TEST_ENABLED
};

static const SDLTest_TestCaseReference datagramTestClaimReplyRouting = {
    TestClaimRepliesReturnToOriginatingSeats,
    "DatagramClaimRepliesReturnToOriginatingSeats",
    "Lobby claims rooms from source address/port and each unicast reply returns to its own seat",
    TEST_ENABLED
};

static const SDLTest_TestCaseReference datagramTestUnknownSourcePair = {
    TestUnknownSourcePairIsNotClaimed,
    "DatagramUnknownSourcePairIsNotClaimed",
    "Payload content cannot claim a room; only a registered source address/port pair gets replies",
    TEST_ENABLED
};

static const SDLTest_TestCaseReference datagramTestBoundariesAndPayloads = {
    TestDatagramBoundariesAndPayloads,
    "DatagramBoundariesAndPayloads",
    "Separate sends stay separate datagrams with intact lengths and payloads across a round trip",
    TEST_ENABLED
};

static const SDLTest_TestCaseReference datagramTestBroadcastPermission = {
    TestBroadcastRequiresBroadcastPermission,
    "DatagramBroadcastRequiresBroadcastPermission",
    "A socket without ALLOW_BROADCAST refuses broadcast sends while unicast still works",
    TEST_ENABLED
};

static const SDLTest_TestCaseReference *datagramTestCases[] = {
    &datagramTestTwoRoomsSameHost,
    &datagramTestClaimReplyRouting,
    &datagramTestUnknownSourcePair,
    &datagramTestBoundariesAndPayloads,
    &datagramTestBroadcastPermission,
    NULL
};

static SDLTest_TestSuiteReference datagramTestSuite = {
    "Datagram",
    NULL,
    datagramTestCases,
    NULL
};

static SDLTest_TestSuiteReference *testSuites[] = {
    &datagramTestSuite,
    NULL
};

int main(int argc, char *argv[])
{
    SDLTest_CommonState *state;
    SDLTest_TestSuiteRunner *runner;
    int result;

    state = SDLTest_CommonCreateState(argv, 0);
    if (!state) {
        return 1;
    }

    /* The runner registers the harness arguments (--filter, --seed, ...) with
       the common state, so it has to exist before the command line is parsed. */
    runner = SDLTest_CreateTestSuiteRunner(state, testSuites);
    if (!runner) {
        SDLTest_CommonDestroyState(state);
        return 1;
    }

    for (int i = 1; i < argc;) {
        int consumed = SDLTest_CommonArg(state, i);
        if (consumed <= 0) {
            static const char *options[] = { NULL };
            SDLTest_CommonLogUsage(state, argv[0], options);
            SDLTest_DestroyTestSuiteRunner(runner);
            SDLTest_CommonDestroyState(state);
            return 1;
        }
        i += consumed;
    }

    /* SDL3_net does not need any SDL subsystem initialized. */
    if (!NET_Init()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "NET_Init failed: %s", SDL_GetError());
        SDLTest_DestroyTestSuiteRunner(runner);
        SDLTest_CommonDestroyState(state);
        return 1;
    }

    result = SDLTest_ExecuteTestSuiteRunner(runner);

    NET_Quit();
    SDLTest_DestroyTestSuiteRunner(runner);
    SDLTest_CommonDestroyState(state);
    return result;
}
