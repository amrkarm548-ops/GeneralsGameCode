#include "PreRTS.h"	// This must go first in EVERY cpp file in the GameEngine

#include "GameLogic/System/Bridge/BridgeServer.h"

#include "Common/Energy.h"
#include "Common/MessageStream.h"
#include "Common/Player.h"
#include "Common/PlayerList.h"
#include "Common/ThingFactory.h"
#include "Common/ThingTemplate.h"
#include "GameLogic/GameLogic.h"
#include "GameLogic/Module/BodyModule.h"
#include "GameLogic/Module/ProductionUpdate.h"
#include "GameLogic/Object.h"
#include "GameLogic/TerrainLogic.h"

#include <map>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The bridge listens on the loopback interface only, so nothing outside this
// machine can reach it.
static const unsigned short BRIDGE_PORT = 8123;

BridgeServer *TheBridgeServer = nullptr;

namespace
{
    // Sentinel for "no snapshot has been taken yet" in this match. Using a real
    // value (rather than 0) keeps frame 0 from being mistaken for "not sampled".
    const unsigned int BRIDGE_NO_FRAME = (unsigned int)-1;

    // snprintf wrapper that never lets the running length run past the buffer.
    // snprintf reports the length it would have written, so a truncated result
    // is clamped here instead of being trusted.
    void appendFormat(char *out, int outSize, int &length, const char *format, ...)
    {
        if (out == nullptr || length < 0 || length >= outSize)
            return;

        int remaining = outSize - length;
        va_list args;
        va_start(args, format);
        int written = vsnprintf(out + length, remaining, format, args);
        va_end(args);

        if (written < 0)
            return;

        if (written >= remaining)
            length = outSize - 1;	// truncated; keep the terminator valid
        else
            length += written;
    }

    // Copy a name into dst keeping printable ASCII only. Any quote, backslash or
    // non-printable byte becomes '_' so an unexpected byte can never break out
    // of the JSON string it is written into.
    void sanitizeName(const char *src, char *dst, int dstSize)
    {
        int i = 0;
        if (dst == nullptr || dstSize <= 0)
            return;

        if (src != nullptr)
        {
            for (; src[i] != 0 && i < dstSize - 1; ++i)
            {
                unsigned char c = (unsigned char)src[i];
                if (c == '"' || c == '\\' || c < 0x20 || c > 0x7e)
                    dst[i] = '_';
                else
                    dst[i] = (char)c;
            }
        }
        dst[i] = 0;
    }

    // Health as a 0..1 ratio. getMaxHealth() can be zero for a few effect
    // objects, so the division is guarded and reports 0.0 rather than a NaN.
    Real objectHealthRatio(Object *obj)
    {
        if (obj == nullptr)
            return 0.0f;

        BodyModuleInterface *body = obj->getBodyModule();
        if (body == nullptr)
            return 0.0f;

        Real maxHealth = body->getMaxHealth();
        if (maxHealth <= 0.0f)
            return 0.0f;

        Real health = body->getHealth();
        if (health < 0.0f)
            health = 0.0f;
        if (health > maxHealth)
            health = maxHealth;		// a few modules over-heal; clamp for sane output

        return health / maxHealth;
    }

    // Append one object as a JSON fragment. withSeen adds the fog qualifier that
    // enemy_known entries carry; own entries omit it.
    void appendObjectFragment(char *out, int outSize, int &length, Object *obj, Bool withSeen, const char *seen)
    {
        if (obj == nullptr)
            return;

        const Coord3D *pos = obj->getPosition();
        Real x = (pos != nullptr) ? pos->x : 0.0f;
        Real y = (pos != nullptr) ? pos->y : 0.0f;
        Real hp = objectHealthRatio(obj);
        int isBuilding = obj->isKindOf(KINDOF_STRUCTURE) ? 1 : 0;

        // Coarse class for the caller: neutral immobile / always-visible objects
        // are map scenery (trees, rocks, neutral decorations), any other structure
        // is a building, everything else is a unit. The existing "b" flag is left
        // untouched for compatibility.
        const char *kind = "unit";
        if ((obj->isKindOf(KINDOF_ALWAYS_VISIBLE) || obj->isKindOf(KINDOF_IMMOBILE)) && obj->isNeutralControlled())
            kind = "scenery";
        else if (obj->isKindOf(KINDOF_STRUCTURE))
            kind = "building";

        char typeName[48];
        const ThingTemplate *tpl = obj->getTemplate();
        sanitizeName((tpl != nullptr) ? tpl->getName().str() : "", typeName, (int)sizeof(typeName));

        if (withSeen)
        {
            appendFormat(out, outSize, length,
                "{\"id\":%d,\"type\":\"%s\",\"x\":%.2f,\"y\":%.2f,\"hp\":%.2f,\"b\":%d,\"k\":\"%s\",\"seen\":\"%s\"}",
                (int)obj->getID(), typeName, (double)x, (double)y, (double)hp, isBuilding, kind, seen);
        }
        else
        {
            appendFormat(out, outSize, length,
                "{\"id\":%d,\"type\":\"%s\",\"x\":%.2f,\"y\":%.2f,\"hp\":%.2f,\"b\":%d,\"k\":\"%s\"}",
                (int)obj->getID(), typeName, (double)x, (double)y, (double)hp, isBuilding, kind);
        }
    }

    // Copy the value of one "key=value" pair out of a bounded query string
    // (the part of the request after '?', with no trailing space or CRLF).
    // Returns TRUE only when the key is present; an empty value is still a hit.
    Bool queryGetValue(const char *query, int queryLength, const char *key, char *outValue, int outValueSize)
    {
        if (outValue != nullptr && outValueSize > 0)
            outValue[0] = 0;

        if (query == nullptr || key == nullptr || outValue == nullptr || outValueSize <= 0 || queryLength <= 0)
            return FALSE;

        const int keyLength = (int)strlen(key);
        int tokenStart = 0;

        while (tokenStart < queryLength)
        {
            // A token runs from tokenStart up to the next '&' (or the end).
            int tokenEnd = tokenStart;
            while (tokenEnd < queryLength && query[tokenEnd] != '&')
                ++tokenEnd;

            // Locate the '=' inside this token, if any.
            int equalsAt = -1;
            int scan;
            for (scan = tokenStart; scan < tokenEnd; ++scan)
            {
                if (query[scan] == '=')
                {
                    equalsAt = scan;
                    break;
                }
            }

            if (equalsAt >= 0 && (equalsAt - tokenStart) == keyLength &&
                strncmp(query + tokenStart, key, keyLength) == 0)
            {
                int valueStart = equalsAt + 1;
                int valueLength = tokenEnd - valueStart;
                if (valueLength > outValueSize - 1)
                    valueLength = outValueSize - 1;
                memcpy(outValue, query + valueStart, valueLength);
                outValue[valueLength] = 0;
                return TRUE;
            }

            tokenStart = tokenEnd + 1;
        }

        return FALSE;
    }

    // Strict decimal integer parse: the whole string must be a number.
    Bool parseLongValue(const char *text, long &outValue)
    {
        if (text == nullptr || text[0] == 0)
            return FALSE;

        char *end = nullptr;
        long parsed = strtol(text, &end, 10);
        if (end == text || end == nullptr || *end != 0)
            return FALSE;

        outValue = parsed;
        return TRUE;
    }

    // Strict real parse that also rejects NaN and infinities, so a bad /order
    // coordinate can never reach the logic as a non-finite position.
    Bool parseRealValue(const char *text, Real &outValue)
    {
        if (text == nullptr || text[0] == 0)
            return FALSE;

        char *end = nullptr;
        double parsed = strtod(text, &end);
        if (end == text || end == nullptr || *end != 0)
            return FALSE;

        if (parsed != parsed)			// NaN
            return FALSE;
        if (parsed > 1.0e30 || parsed < -1.0e30)	// +/- infinity or absurd magnitude
            return FALSE;

        outValue = (Real)parsed;
        return TRUE;
    }

    // ---- previous-refresh snapshot used to derive created/destroyed/damaged ----
    // It stores plain values (never Object pointers): an object can be destroyed
    // between two refreshes, so the event for it must be built from remembered
    // data, not from a dangling pointer.
    struct PrevEntry
    {
        float hp;
        float x;
        float y;
        char  type[48];
    };

    typedef std::map<unsigned int, PrevEntry> SnapshotMap;

    SnapshotMap  s_prevSnapshot;                  // cleared by init() / player change
    unsigned int s_prevFrame = BRIDGE_NO_FRAME;   // frame of the last snapshot

    // ---- "ever seen clear" ledger ------------------------------------------
    // The engine's per-object fog status cannot be trusted on its own:
    // OBJECTSHROUD_FOGGED means "seen before, not visible now", but the engine's
    // own per-player "ever seen" flag is not publicly readable, so a fresh match
    // wrongly reports hundreds of map objects (trees, SupplyDocks, castles, ...)
    // as FOGGED even though the observed player never actually saw them -- a
    // fog-of-war cheat. The bridge therefore keeps its own record of the
    // (playerIndex, ObjectID) pairs it has itself observed as OBJECTSHROUD_CLEAR
    // while serving /state for that player. An object may be reported as "fogged"
    // only when that exact pair is in this ledger; otherwise it is not reported
    // at all.
    //
    // Storage: a fixed open-addressing table (linear probe) plus a FIFO ring of
    // the same keys. It is bounded (BRIDGE_SEEN_CAPACITY pairs), never allocates
    // after the first clear, and a lookup is a short probe. The key carries the
    // player index, so each player keeps its own memory and switching the
    // observed player cannot corrupt it. The ledger is cleared only when the
    // match changes, detected by the logic frame going backwards (a reload
    // restarts the frame counter and reuses object ids, making old pairs stale).
    enum { BRIDGE_SEEN_SLOTS = 16384, BRIDGE_SEEN_CAPACITY = 8192 };
    const int BRIDGE_SEEN_EMPTY = -1;

    struct SeenKey
    {
        int player;		// player index, or BRIDGE_SEEN_EMPTY when the slot is free
        int id;			// ObjectID
    };

    SeenKey s_seenTable[BRIDGE_SEEN_SLOTS];		// open-addressing hash of live pairs
    SeenKey s_seenOrder[BRIDGE_SEEN_CAPACITY];	// FIFO ring, oldest evicted first
    int     s_seenOrderCount = 0;
    int     s_seenOrderWrite = 0;
    Bool    s_seenReady = FALSE;
    unsigned int s_seenFrame = BRIDGE_NO_FRAME;

    // Mix (player, id) into a slot index. Only needs a decent avalanche so that
    // nearby object ids do not land in the same slot.
    unsigned int seenHash(int player, int id)
    {
        unsigned int h = ((unsigned int)player + 1u) * 0x9E3779B1u;
        h ^= ((unsigned int)id + 1u) * 0x85EBCA6Bu;
        h ^= h >> 15;
        return h;
    }

    // Drop every remembered pair. Called on init and when the match changes.
    void seenLedgerClear()
    {
        int i;
        for (i = 0; i < BRIDGE_SEEN_SLOTS; ++i)
            s_seenTable[i].player = BRIDGE_SEEN_EMPTY;
        s_seenOrderCount = 0;
        s_seenOrderWrite = 0;
        s_seenFrame = BRIDGE_NO_FRAME;
        s_seenReady = TRUE;
    }

    // Remove one pair from the table with backward-shift deletion, so no
    // tombstone is ever left behind to break a later probe chain.
    void seenLedgerErase(int player, int id)
    {
        const unsigned int mask = (unsigned int)BRIDGE_SEEN_SLOTS - 1u;
        unsigned int slot = seenHash(player, id) & mask;
        while (s_seenTable[slot].player != BRIDGE_SEEN_EMPTY)
        {
            if (s_seenTable[slot].player == player && s_seenTable[slot].id == id)
                break;
            slot = (slot + 1) & mask;
        }
        if (s_seenTable[slot].player == BRIDGE_SEEN_EMPTY)
            return;			// not present (should not happen)

        unsigned int hole = slot;
        unsigned int scan = slot;
        for (;;)
        {
            scan = (scan + 1) & mask;
            if (s_seenTable[scan].player == BRIDGE_SEEN_EMPTY)
                break;

            unsigned int home = seenHash(s_seenTable[scan].player, s_seenTable[scan].id) & mask;
            Bool moveBack;
            if (hole <= scan)
                moveBack = (home <= hole || home > scan);
            else
                moveBack = (home <= hole && home > scan);

            if (moveBack)
            {
                s_seenTable[hole] = s_seenTable[scan];
                s_seenTable[scan].player = BRIDGE_SEEN_EMPTY;
                hole = scan;
            }
        }
    }

    // Remember (player, id). A no-op when it is already remembered.
    void seenLedgerAdd(int player, int id)
    {
        if (!s_seenReady)
            seenLedgerClear();

        const unsigned int mask = (unsigned int)BRIDGE_SEEN_SLOTS - 1u;
        unsigned int slot = seenHash(player, id) & mask;
        while (s_seenTable[slot].player != BRIDGE_SEEN_EMPTY)
        {
            if (s_seenTable[slot].player == player && s_seenTable[slot].id == id)
                return;			// already remembered
            slot = (slot + 1) & mask;
        }

        // Bound the ledger: before adding a brand-new pair, evict the oldest one.
        if (s_seenOrderCount >= BRIDGE_SEEN_CAPACITY)
        {
            seenLedgerErase(s_seenOrder[s_seenOrderWrite].player, s_seenOrder[s_seenOrderWrite].id);
            slot = seenHash(player, id) & mask;		// the erase may have moved the free slot
            while (s_seenTable[slot].player != BRIDGE_SEEN_EMPTY)
                slot = (slot + 1) & mask;
        }
        else
        {
            ++s_seenOrderCount;
        }

        s_seenTable[slot].player = player;
        s_seenTable[slot].id = id;

        s_seenOrder[s_seenOrderWrite].player = player;
        s_seenOrder[s_seenOrderWrite].id = id;
        s_seenOrderWrite = (s_seenOrderWrite + 1) % BRIDGE_SEEN_CAPACITY;
    }

    // TRUE when the bridge has itself seen this exact pair appear CLEAR.
    Bool seenLedgerHas(int player, int id)
    {
        if (!s_seenReady)
            seenLedgerClear();

        const unsigned int mask = (unsigned int)BRIDGE_SEEN_SLOTS - 1u;
        unsigned int slot = seenHash(player, id) & mask;
        while (s_seenTable[slot].player != BRIDGE_SEEN_EMPTY)
        {
            if (s_seenTable[slot].player == player && s_seenTable[slot].id == id)
                return TRUE;
            slot = (slot + 1) & mask;
        }
        return FALSE;
    }
}

BridgeServer::BridgeServer()
    : m_initialized(false),
      m_listenSocket(INVALID_SOCKET),
      m_stateCacheLength(0),
      m_lastCacheFrame(0),
      m_cacheValid(false),
      m_observedPlayer(0),
      m_eventCount(0),
      m_eventWrite(0),
      m_nextEventSeq(1)
{
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; ++i)
    {
        m_clients[i].socket = INVALID_SOCKET;
        m_clients[i].length = 0;
        m_clients[i].buffer[0] = 0;
    }

    m_stateCache[0] = 0;
    m_eventsBuffer[0] = 0;
    memset(m_events, 0, sizeof(m_events));
}

BridgeServer::~BridgeServer()
{
    shutdown();
}

void BridgeServer::createBridgeServer()
{
    if (TheBridgeServer == nullptr)
        TheBridgeServer = new BridgeServer();
}

void BridgeServer::init()
{
    if (m_initialized)
        return;

    // Request Winsock 2.2. Every failure path below is quiet and non-fatal:
    // the game keeps running with the bridge disabled rather than hanging.
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
        return;

    SOCKET listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSocket == INVALID_SOCKET)
    {
        WSACleanup();
        return;
    }

    sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);	// 127.0.0.1 only
    address.sin_port = htons(BRIDGE_PORT);

    // No SO_REUSEADDR: a second game instance should fail to bind rather than
    // silently steal the port from the first one.
    if (bind(listenSocket, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == SOCKET_ERROR)
    {
        closesocket(listenSocket);
        WSACleanup();
        return;
    }

    if (listen(listenSocket, SOMAXCONN) == SOCKET_ERROR)
    {
        closesocket(listenSocket);
        WSACleanup();
        return;
    }

    // Non-blocking listener: accept() returns WSAEWOULDBLOCK when idle instead
    // of waiting for a client.
    u_long nonBlocking = 1;
    if (ioctlsocket(listenSocket, FIONBIO, &nonBlocking) == SOCKET_ERROR)
    {
        closesocket(listenSocket);
        WSACleanup();
        return;
    }

    m_listenSocket = listenSocket;
    m_initialized = true;

    // A fresh start (first run, or a match reload): drop the cached body and any
    // event history so nothing from the previous match is reported.
    m_stateCacheLength = 0;
    m_cacheValid = false;
    m_lastCacheFrame = 0;
    m_eventCount = 0;
    m_eventWrite = 0;
    m_nextEventSeq = 1;
    s_prevSnapshot.clear();
    s_prevFrame = BRIDGE_NO_FRAME;
    seenLedgerClear();
}

void BridgeServer::update()
{
    if (!m_initialized)
        return;

    // Rebuild the cached state (and record events) on a fixed cadence, not every
    // frame, so the bridge costs almost nothing on the frames in between.
    if (TheGameLogic != nullptr)
    {
        unsigned int frame = TheGameLogic->getFrame();
        if (!m_cacheValid ||
            frame < m_lastCacheFrame ||
            (frame - m_lastCacheFrame) >= (unsigned int)BRIDGE_CACHE_INTERVAL)
        {
            refreshCache();
            m_lastCacheFrame = frame;
        }
    }

    // Ask the OS which sockets are ready right now. The timeout is zero, so
    // this call never waits -- the game frame must not block here.
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(m_listenSocket, &readSet);

    // Hoisted loop counter: the older compilers this project builds with leak
    // a for-loop's int into the enclosing scope, so two loops in one function
    // must not both declare it.
    int i;
    for (i = 0; i < BRIDGE_MAX_CLIENTS; ++i)
    {
        if (m_clients[i].socket != INVALID_SOCKET)
            FD_SET(m_clients[i].socket, &readSet);
    }

    timeval timeout;
    timeout.tv_sec = 0;
    timeout.tv_usec = 0;

    // The first argument is ignored on Windows; select() only inspects the sets.
    int ready = select(0, &readSet, nullptr, nullptr, &timeout);
    if (ready == SOCKET_ERROR || ready <= 0)
        return;

    if (FD_ISSET(m_listenSocket, &readSet))
        acceptClients();

    for (i = 0; i < BRIDGE_MAX_CLIENTS; ++i)
    {
        SOCKET socket = m_clients[i].socket;
        if (socket != INVALID_SOCKET && FD_ISSET(socket, &readSet))
            readClient(i);
    }
}

void BridgeServer::acceptClients()
{
    // Accept at most one new client per frame; the listen backlog holds the
    // rest until later frames.
    sockaddr_in address;
    int addressLength = sizeof(address);
    SOCKET clientSocket = accept(m_listenSocket, reinterpret_cast<sockaddr *>(&address), &addressLength);
    if (clientSocket == INVALID_SOCKET)
        return;

    int slot = -1;
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; ++i)
    {
        if (m_clients[i].socket == INVALID_SOCKET)
        {
            slot = i;
            break;
        }
    }

    if (slot < 0)
    {
        // All slots busy -- drop the newcomer rather than queue more work.
        closesocket(clientSocket);
        return;
    }

    u_long nonBlocking = 1;
    if (ioctlsocket(clientSocket, FIONBIO, &nonBlocking) == SOCKET_ERROR)
    {
        closesocket(clientSocket);
        return;
    }

    // A large send buffer lets a multi-hundred-kilobyte /state body be handed to
    // the kernel in a single send(), so a big reply never stalls a frame.
    int sendBuffer = BRIDGE_SEND_BUFFER;
    setsockopt(clientSocket, SOL_SOCKET, SO_SNDBUF, (const char *)&sendBuffer, sizeof(sendBuffer));

    m_clients[slot].socket = clientSocket;
    m_clients[slot].length = 0;
    m_clients[slot].buffer[0] = 0;
}

void BridgeServer::readClient(int index)
{
    Client &client = m_clients[index];

    int space = BRIDGE_REQUEST_LIMIT - client.length;
    if (space <= 0)
    {
        // The request is already longer than we will accept.
        closeClient(index);
        return;
    }

    char chunk[BRIDGE_READ_CHUNK];
    int received = recv(client.socket, chunk, sizeof(chunk), 0);

    if (received == 0)
    {
        closeClient(index);	// peer closed the connection
        return;
    }

    if (received == SOCKET_ERROR)
    {
        int error = WSAGetLastError();
        if (error == WSAEWOULDBLOCK)
            return;			// no more data available right now
        closeClient(index);
        return;
    }

    int toCopy = (received < space) ? received : space;
    memcpy(client.buffer + client.length, chunk, toCopy);
    client.length += toCopy;
    client.buffer[client.length] = 0;

    // A request is complete once we see the blank line that ends the headers.
    if (strstr(client.buffer, "\r\n\r\n") != nullptr)
    {
        respond(index);
        closeClient(index);
    }
}

// Break the query off a request line that begins with `prefix` (the exact path,
// e.g. "GET /state"), returning its length. Returns -1 when the request is for
// a different path.
static int extractQuery(const char *buffer, const char *prefix, int prefixLength, const char **outQuery)
{
    if (strncmp(buffer, prefix, prefixLength) != 0)
        return -1;

    char after = buffer[prefixLength];
    if (after != ' ' && after != '?' && after != 0)
        return -1;

    const char *query = buffer + prefixLength;
    int length = 0;
    if (*query == '?')
    {
        ++query;			// skip the '?'
        while (query[length] != 0 && query[length] != ' ' &&
               query[length] != '\r' && query[length] != '\n')
            ++length;
    }

    *outQuery = query;
    return length;
}

void BridgeServer::respond(int index)
{
    Client &client = m_clients[index];

    const char *query = nullptr;
    int queryLength = extractQuery(client.buffer, "GET /state", 10, &query);

    if (queryLength >= 0)
    {
        // An optional ?player=N switches the observed player (whose fog both
        // /state and /events respect) and rebuilds the cache immediately.
        if (ThePlayerList != nullptr && query != nullptr)
        {
            char value[BRIDGE_ORDER_VALUE];
            long playerRaw = 0;
            if (queryGetValue(query, queryLength, "player", value, sizeof(value)) &&
                parseLongValue(value, playerRaw) &&
                playerRaw >= 0 && playerRaw < (long)ThePlayerList->getPlayerCount())
            {
                setObservedPlayer((int)playerRaw);
            }
        }

        if (!m_cacheValid)
            refreshCache();

        sendResponse(client.socket, "200 OK", m_stateCache, m_stateCacheLength);
        return;
    }

    queryLength = extractQuery(client.buffer, "GET /events", 11, &query);
    if (queryLength >= 0)
    {
        buildEventsJson(query, queryLength, m_eventsBuffer, sizeof(m_eventsBuffer));
        sendResponse(client.socket, "200 OK", m_eventsBuffer, (int)strlen(m_eventsBuffer));
        return;
    }

    queryLength = extractQuery(client.buffer, "GET /order", 10, &query);
    if (queryLength >= 0)
    {
        char body[256];
        handleOrder(query, queryLength, body, sizeof(body));
        sendResponse(client.socket, "200 OK", body, (int)strlen(body));
        return;
    }

    const char *notFound = "{\"error\":\"not found\"}";
    sendResponse(client.socket, "404 Not Found", notFound, (int)strlen(notFound));
}

void BridgeServer::closeClient(int index)
{
    Client &client = m_clients[index];
    if (client.socket != INVALID_SOCKET)
    {
        closesocket(client.socket);
        client.socket = INVALID_SOCKET;
    }
    client.length = 0;
}

void BridgeServer::sendAll(SOCKET socket, const char *data, int length)
{
    // Bounded non-blocking writes. A small loopback response normally fits the
    // socket buffer and completes on the first call; if a send would block we
    // retry a couple of times and then give up rather than stall a frame.
    int sent = 0;
    int blockedAttempts = 0;
    while (sent < length && blockedAttempts < 3)
    {
        int result = send(socket, data + sent, length - sent, 0);
        if (result == SOCKET_ERROR)
        {
            if (WSAGetLastError() == WSAEWOULDBLOCK)
            {
                ++blockedAttempts;
                continue;
            }
            return;
        }
        sent += result;
    }
}

// Send a complete HTTP/1.1 response: headers, then the body as a second write.
// Splitting the two avoids a second large buffer just to concatenate them.
void BridgeServer::sendResponse(SOCKET socket, const char *status, const char *body, int bodyLength)
{
    if (body == nullptr || bodyLength < 0)
        bodyLength = 0;

    char header[256];
    int written = snprintf(header, sizeof(header),
        "HTTP/1.1 %s\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, bodyLength);

    if (written < 0)
        return;

    int headerLength = (written < (int)sizeof(header)) ? written : (int)sizeof(header) - 1;
    sendAll(socket, header, headerLength);

    if (bodyLength > 0)
        sendAll(socket, body, bodyLength);
}

void BridgeServer::setObservedPlayer(int playerIndex)
{
    if (playerIndex == m_observedPlayer)
        return;

    m_observedPlayer = playerIndex;

    // The snapshot was scoped to the old player's fog of war, so drop it: the
    // next refresh would otherwise report a burst of spurious created/destroyed
    // events for objects that only differ because the viewer changed.
    s_prevSnapshot.clear();
    s_prevFrame = BRIDGE_NO_FRAME;
    m_cacheValid = false;
    refreshCache();
}

void BridgeServer::refreshCache()
{
    buildStateJson(m_stateCache, sizeof(m_stateCache));
    m_stateCacheLength = (int)strlen(m_stateCache);
    m_cacheValid = true;

    // ---- advance the event snapshot (only meaningful while a match runs) ----
    if (TheGameLogic == nullptr || ThePlayerList == nullptr)
    {
        s_prevSnapshot.clear();
        s_prevFrame = BRIDGE_NO_FRAME;
        return;
    }

    Int playerCount = ThePlayerList->getPlayerCount();
    Int observed = m_observedPlayer;
    if (observed < 0 || observed >= playerCount)
        observed = 0;

    unsigned int frame = TheGameLogic->getFrame();

    // The very first sample of a match, or a frame that went backwards (a match
    // reload), primes the snapshot without emitting a created event for every
    // object already on the map.
    Bool firstSample = (s_prevFrame == BRIDGE_NO_FRAME);
    if (!firstSample && frame < s_prevFrame)
    {
        s_prevSnapshot.clear();
        firstSample = TRUE;
    }

    SnapshotMap current;

    Object *obj = TheGameLogic->getFirstObject();
    while (obj != nullptr)
    {
        Object *next = obj->getNextObject();

        Player *owner = obj->getControllingPlayer();
        Bool isOwn = (owner != nullptr && owner->getPlayerIndex() == observed);

        Bool known = isOwn;
        ObjectShroudStatus ss = OBJECTSHROUD_SHROUDED;
        if (!known)
        {
            ss = obj->getShroudedStatus(observed);
            // No cheating: only CLEAR or FOGGED objects are ever tracked.
            known = (ss == OBJECTSHROUD_CLEAR || ss == OBJECTSHROUD_FOGGED);
        }

        if (known)
        {
            PrevEntry entry;
            entry.hp = objectHealthRatio(obj);
            const Coord3D *pos = obj->getPosition();
            entry.x = (pos != nullptr) ? pos->x : 0.0f;
            entry.y = (pos != nullptr) ? pos->y : 0.0f;
            const ThingTemplate *tpl = obj->getTemplate();
            sanitizeName((tpl != nullptr) ? tpl->getName().str() : "", entry.type, (int)sizeof(entry.type));
            current[(unsigned int)obj->getID()] = entry;
        }

        obj = next;
    }

    if (!firstSample)
    {
        SnapshotMap::iterator it;

        // created / damaged: walk the new snapshot and compare with the old one.
        for (it = current.begin(); it != current.end(); ++it)
        {
            SnapshotMap::iterator prev = s_prevSnapshot.find(it->first);
            if (prev == s_prevSnapshot.end())
            {
                pushEvent(BRIDGE_EVENT_CREATED, (int)it->first,
                    it->second.x, it->second.y, it->second.hp, it->second.type, -1, frame);
            }
            else if (it->second.hp < prev->second.hp)
            {
                pushEvent(BRIDGE_EVENT_DAMAGED, (int)it->first,
                    it->second.x, it->second.y, it->second.hp, it->second.type, -1, frame);
            }
        }

        // destroyed: anything in the old snapshot that is gone now.
        for (it = s_prevSnapshot.begin(); it != s_prevSnapshot.end(); ++it)
        {
            if (current.find(it->first) == current.end())
            {
                pushEvent(BRIDGE_EVENT_DESTROYED, (int)it->first,
                    it->second.x, it->second.y, it->second.hp, it->second.type, -1, frame);
            }
        }
    }

    s_prevSnapshot.swap(current);
    s_prevFrame = frame;
}

void BridgeServer::pushEvent(int kind, int id, float x, float y, float hp, const char *type, int by, unsigned int tick)
{
    BridgeEvent &event = m_events[m_eventWrite];

    event.seq = m_nextEventSeq++;
    event.tick = tick;
    event.kind = kind;
    event.id = id;
    event.x = x;
    event.y = y;
    event.hp = hp;
    event.by = by;
    sanitizeName(type, event.type, (int)sizeof(event.type));

    m_eventWrite = (m_eventWrite + 1) % BRIDGE_EVENT_CAPACITY;
    if (m_eventCount < BRIDGE_EVENT_CAPACITY)
        ++m_eventCount;
}

void BridgeServer::buildStateJson(char *out, int outSize)
{
    if (out == nullptr || outSize <= 0)
        return;

    // Before a match is loaded the game singletons may be null.
    if (ThePlayerList == nullptr || TheGameLogic == nullptr)
    {
        snprintf(out, outSize, "{\"ready\":false}");
        return;
    }

    // The seen-ledger maps a (player, id) pair to "this bridge saw it clear". The
    // frame counter restarts and object ids are reused on a match reload, so a
    // frame that ran backwards means every remembered pair is now stale.
    unsigned int matchFrame = TheGameLogic->getFrame();
    if (!s_seenReady)
        seenLedgerClear();
    else if (s_seenFrame != BRIDGE_NO_FRAME && matchFrame < s_seenFrame)
        seenLedgerClear();
    s_seenFrame = matchFrame;

    Int playerCount = ThePlayerList->getPlayerCount();
    Int observed = m_observedPlayer;
    if (observed < 0 || observed >= playerCount)
        observed = 0;

    int length = 0;
    appendFormat(out, outSize, length,
        "{\"ready\":true,\"tick\":%u,\"paused\":%s,\"objects\":%u,\"players\":[",
        (unsigned int)TheGameLogic->getFrame(),
        TheGameLogic->isGamePaused() ? "true" : "false",
        (unsigned int)TheGameLogic->getObjectCount());

    // The players array keeps the shape it always had (i + money).
    Int i;
    for (i = 0; i < playerCount; ++i)
    {
        Player *player = ThePlayerList->getNthPlayer(i);
        UnsignedInt money = 0;
        if (player != nullptr && player->getMoney() != nullptr)
            money = player->getMoney()->countMoney();

        appendFormat(out, outSize, length, "%s{\"i\":%d,\"money\":%u}",
            (i > 0) ? "," : "", (int)i, (unsigned int)money);
    }

    appendFormat(out, outSize, length, "]");

    // ---- playable map extent, so a caller can clamp /order destinations ----
    // getExtent() reports the playable region in world units (lo .. hi). The
    // non-playable border strip lives only in the W3D device height map and has
    // no cheap logic-side getter, so it is deliberately not reported rather than
    // guessed. The key is emitted only when the terrain logic exists.
    if (TheTerrainLogic != nullptr)
    {
        Region3D region;
        region.lo.x = region.lo.y = region.lo.z = 0.0f;
        region.hi.x = region.hi.y = region.hi.z = 0.0f;
        TheTerrainLogic->getExtent(&region);

        appendFormat(out, outSize, length,
            ",\"map\":{\"minX\":%.2f,\"minY\":%.2f,\"maxX\":%.2f,\"maxY\":%.2f}",
            (double)region.lo.x, (double)region.lo.y, (double)region.hi.x, (double)region.hi.y);
    }

    // ---- the observed player, with money and power ----
    Player *viewer = (playerCount > 0) ? ThePlayerList->getNthPlayer(observed) : nullptr;
    unsigned int viewerMoney = 0;
    int produced = 0;
    int consumed = 0;
    if (viewer != nullptr)
    {
        if (viewer->getMoney() != nullptr)
            viewerMoney = viewer->getMoney()->countMoney();
        if (viewer->getEnergy() != nullptr)
        {
            produced = viewer->getEnergy()->getProduction();
            consumed = viewer->getEnergy()->getConsumption();
        }
    }

    appendFormat(out, outSize, length,
        ",\"player\":{\"index\":%d,\"money\":%u,\"power\":{\"produced\":%d,\"consumed\":%d}}",
        (int)observed, viewerMoney, produced, consumed);

    // ---- own objects, then the enemy objects the viewer may know about ----
    // One shared budget bounds the total number of objects in the reply.
    int emitted = 0;

    appendFormat(out, outSize, length, ",\"own\":[");
    Object *obj = TheGameLogic->getFirstObject();
    while (obj != nullptr)
    {
        Object *next = obj->getNextObject();
        if (emitted >= BRIDGE_MAX_OBJECTS)
            break;

        Player *owner = obj->getControllingPlayer();
        if (owner != nullptr && owner->getPlayerIndex() == observed)
        {
            appendFormat(out, outSize, length, "%s", (emitted > 0) ? "," : "");
            appendObjectFragment(out, outSize, length, obj, FALSE, nullptr);
            ++emitted;
        }

        obj = next;
    }

    appendFormat(out, outSize, length, "],\"enemy_known\":[");
    int enemyEmitted = 0;
    obj = TheGameLogic->getFirstObject();
    while (obj != nullptr)
    {
        Object *next = obj->getNextObject();
        if (emitted >= BRIDGE_MAX_OBJECTS)
            break;

        Player *owner = obj->getControllingPlayer();
        Bool isOwn = (owner != nullptr && owner->getPlayerIndex() == observed);
        if (!isOwn)
        {
            ObjectShroudStatus ss = obj->getShroudedStatus(observed);

            // No cheating: SHROUDED is never emitted, and FOGGED is emitted only
            // when this bridge has itself seen that exact (player, id) pair clear
            // in this match. A FOGGED object the bridge never saw clear is the
            // engine's stale "seen before" memory talking, so it is dropped.
            const char *seen = nullptr;
            if (ss == OBJECTSHROUD_CLEAR)
            {
                seenLedgerAdd(observed, (int)obj->getID());
                seen = "clear";
            }
            else if (ss == OBJECTSHROUD_FOGGED && seenLedgerHas(observed, (int)obj->getID()))
            {
                seen = "fogged";
            }

            if (seen != nullptr)
            {
                appendFormat(out, outSize, length, "%s", (enemyEmitted > 0) ? "," : "");
                appendObjectFragment(out, outSize, length, obj, TRUE, seen);
                ++enemyEmitted;
                ++emitted;
            }
        }

        obj = next;
    }

    appendFormat(out, outSize, length, "]");

    if (emitted >= BRIDGE_MAX_OBJECTS)
        appendFormat(out, outSize, length, ",\"truncated\":true");

    appendFormat(out, outSize, length, "}");
}

void BridgeServer::buildEventsJson(const char *query, int queryLength, char *out, int outSize)
{
    if (out == nullptr || outSize <= 0)
        return;

    // ?since=N returns only events with a sequence greater than N. A missing or
    // malformed value means "everything still buffered".
    long sinceRaw = 0;
    char value[BRIDGE_ORDER_VALUE];
    if (queryGetValue(query, queryLength, "since", value, sizeof(value)))
        parseLongValue(value, sinceRaw);

    unsigned int newest = (m_nextEventSeq > 0) ? (m_nextEventSeq - 1) : 0;

    int length = 0;
    appendFormat(out, outSize, length,
        "{\"tick\":%u,\"seq\":%u,\"observed\":%d,\"events\":[",
        (TheGameLogic != nullptr) ? (unsigned int)TheGameLogic->getFrame() : 0u,
        newest, m_observedPlayer);

    // Walk the ring oldest -> newest and emit everything newer than `since`.
    int start = (m_eventWrite - m_eventCount + BRIDGE_EVENT_CAPACITY) % BRIDGE_EVENT_CAPACITY;
    int emitted = 0;
    int i;
    for (i = 0; i < m_eventCount; ++i)
    {
        BridgeEvent &event = m_events[(start + i) % BRIDGE_EVENT_CAPACITY];
        if ((long)event.seq <= sinceRaw)
            continue;

        const char *kindText = "damaged";
        if (event.kind == BRIDGE_EVENT_CREATED)
            kindText = "created";
        else if (event.kind == BRIDGE_EVENT_DESTROYED)
            kindText = "destroyed";

        appendFormat(out, outSize, length,
            "%s{\"seq\":%u,\"t\":%u,\"kind\":\"%s\",\"id\":%d,\"type\":\"%s\",\"x\":%.2f,\"y\":%.2f,\"hp\":%.2f,\"by\":%d}",
            (emitted > 0) ? "," : "", event.seq, event.tick, kindText, event.id, event.type,
            (double)event.x, (double)event.y, (double)event.hp, event.by);
        ++emitted;
    }

    appendFormat(out, outSize, length, "]}");
}

void BridgeServer::handleOrder(const char *query, int queryLength, char *out, int outSize)
{
    // Orders only make sense while a real match is running. In the shell (or
    // before a match loads) the logic has no selection to act on, so refuse
    // rather than silently no-op.
    if (TheGameLogic == nullptr || ThePlayerList == nullptr ||
        !TheGameLogic->isInGame() || TheGameLogic->isInShellGame())
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"no game\"}");
        return;
    }

    char value[BRIDGE_ORDER_VALUE];

    // ---- player index ----------------------------------------------------
    long playerRaw = 0;
    if (!queryGetValue(query, queryLength, "p", value, sizeof(value)) ||
        !parseLongValue(value, playerRaw) ||
        playerRaw < 0 || playerRaw >= (long)ThePlayerList->getPlayerCount())
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad player\"}");
        return;
    }

    const Int playerIndex = (Int)playerRaw;
    Player *player = ThePlayerList->getNthPlayer(playerIndex);
    if (player == nullptr)
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad player\"}");
        return;
    }

    // ---- unit ids --------------------------------------------------------
    // The command messages carry no object list of their own: the logic applies
    // MSG_DO_MOVETO / MSG_DO_ATTACK_OBJECT to the issuing player's *current
    // selection*. So the requested ids are resolved here (live objects owned by
    // that player only) and become a leading MSG_CREATE_SELECTED_GROUP.
    char idsValue[BRIDGE_ORDER_VALUE];
    if (!queryGetValue(query, queryLength, "ids", idsValue, sizeof(idsValue)) || idsValue[0] == 0)
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"no units\"}");
        return;
    }

    ObjectID accepted[BRIDGE_MAX_ORDER_IDS];
    int acceptedCount = 0;
    const char *cursor = idsValue;
    while (*cursor != 0 && acceptedCount < BRIDGE_MAX_ORDER_IDS)
    {
        const char *comma = strchr(cursor, ',');
        int tokenLength = comma ? (int)(comma - cursor) : (int)strlen(cursor);

        if (tokenLength > 0)
        {
            char token[32];
            if (tokenLength >= (int)sizeof(token))
                tokenLength = (int)sizeof(token) - 1;
            memcpy(token, cursor, tokenLength);
            token[tokenLength] = 0;

            long idRaw = 0;
            if (parseLongValue(token, idRaw) && idRaw >= 0)
            {
                ObjectID id = (ObjectID)idRaw;
                Object *obj = TheGameLogic->findObjectByID(id);
                if (obj != nullptr && obj->getControllingPlayer() == player)
                    accepted[acceptedCount++] = id;
            }
        }

        if (comma == nullptr)
            break;
        cursor = comma + 1;
    }

    if (acceptedCount <= 0)
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"no units\"}");
        return;
    }

    // ---- order kind ------------------------------------------------------
    char kindValue[BRIDGE_ORDER_VALUE];
    if (!queryGetValue(query, queryLength, "k", kindValue, sizeof(kindValue)))
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad order\"}");
        return;
    }

    GameMessage::Type orderType = GameMessage::MSG_INVALID;
    Coord3D location;
    location.x = 0;
    location.y = 0;
    location.z = 0;
    ObjectID attackTarget = (ObjectID)0;
    Int  orderTemplateID = 0;		// MSG_QUEUE_UNIT_CREATE / MSG_DOZER_CONSTRUCT
    Int  orderProductionID = 0;		// MSG_QUEUE_UNIT_CREATE
    Real orderAngle = 0.0f;		// MSG_DOZER_CONSTRUCT

    if (strcmp(kindValue, "move") == 0)
    {
        Real xValue = 0;
        Real yValue = 0;
        if (!queryGetValue(query, queryLength, "x", value, sizeof(value)) || !parseRealValue(value, xValue) ||
            !queryGetValue(query, queryLength, "y", value, sizeof(value)) || !parseRealValue(value, yValue))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad coords\"}");
            return;
        }
        location.x = xValue;
        location.y = yValue;
        location.z = 0;
        orderType = GameMessage::MSG_DO_MOVETO;
    }
    else if (strcmp(kindValue, "attack") == 0)
    {
        long targetRaw = 0;
        if (!queryGetValue(query, queryLength, "target", value, sizeof(value)) ||
            !parseLongValue(value, targetRaw) || targetRaw < 0 ||
            TheGameLogic->findObjectByID((ObjectID)targetRaw) == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad target\"}");
            return;
        }
        attackTarget = (ObjectID)targetRaw;
        orderType = GameMessage::MSG_DO_ATTACK_OBJECT;
    }
    else if (strcmp(kindValue, "train") == 0)
    {
        // The logic reads the producer from the *current selection*, so exactly one
        // id (the producer) is required; passing several is refused with this text.
        if (acceptedCount != 1)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"train needs one producer id\"}");
            return;
        }

        char templateValue[BRIDGE_ORDER_VALUE];
        if (TheThingFactory == nullptr ||
            !queryGetValue(query, queryLength, "tt", templateValue, sizeof(templateValue)) ||
            templateValue[0] == 0)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        const ThingTemplate *tpl = TheThingFactory->findTemplate(AsciiString(templateValue));
        if (tpl == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        // The producer must own a production interface; its requestUniqueUnitID()
        // reserves the queue slot, exactly the call the control bar makes.
        Object *producer = TheGameLogic->findObjectByID(accepted[0]);
        ProductionUpdateInterface *pu = (producer != nullptr) ? producer->getProductionUpdateInterface() : nullptr;
        if (pu == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad producer\"}");
            return;
        }

        orderTemplateID = (Int)tpl->getTemplateID();
        orderProductionID = (Int)pu->requestUniqueUnitID();
        orderType = GameMessage::MSG_QUEUE_UNIT_CREATE;
    }
    else if (strcmp(kindValue, "build") == 0)
    {
        // One dozer/worker places one structure; the logic takes the builder from
        // the *current selection*, so exactly one id is required and several are
        // refused with this text.
        if (acceptedCount != 1)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"build needs one dozer id\"}");
            return;
        }

        char templateValue[BRIDGE_ORDER_VALUE];
        if (TheThingFactory == nullptr ||
            !queryGetValue(query, queryLength, "tt", templateValue, sizeof(templateValue)) ||
            templateValue[0] == 0)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        const ThingTemplate *tpl = TheThingFactory->findTemplate(AsciiString(templateValue));
        if (tpl == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        Real xValue = 0;
        Real yValue = 0;
        if (!queryGetValue(query, queryLength, "x", value, sizeof(value)) || !parseRealValue(value, xValue) ||
            !queryGetValue(query, queryLength, "y", value, sizeof(value)) || !parseRealValue(value, yValue))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad coords\"}");
            return;
        }

        // The angle is optional; when absent the structure faces 0.
        orderAngle = 0.0f;
        if (queryGetValue(query, queryLength, "a", value, sizeof(value)) && !parseRealValue(value, orderAngle))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad angle\"}");
            return;
        }

        location.x = xValue;
        location.y = yValue;
        location.z = 0;
        orderTemplateID = (Int)tpl->getTemplateID();
        orderType = GameMessage::MSG_DOZER_CONSTRUCT;
    }
    else
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad order\"}");
        return;
    }

    // ---- build the command list -----------------------------------------
    CommandList *list = new CommandList();
    if (list == nullptr)
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }

    GameMessage *selectMessage = newInstance(GameMessage)(GameMessage::MSG_CREATE_SELECTED_GROUP_NO_SOUND);
    GameMessage *orderMessage = nullptr;

    if (selectMessage != nullptr)
    {
        selectMessage->friend_setPlayerIndex(playerIndex);
        selectMessage->appendBooleanArgument(TRUE);	// TRUE = replace the selection
        int i;
        for (i = 0; i < acceptedCount; ++i)
            selectMessage->appendObjectIDArgument(accepted[i]);
        list->appendMessage(selectMessage);

        orderMessage = newInstance(GameMessage)(orderType);
    }

    if (orderMessage != nullptr)
    {
        orderMessage->friend_setPlayerIndex(playerIndex);
        if (orderType == GameMessage::MSG_DO_MOVETO)
        {
            orderMessage->appendLocationArgument(location);
        }
        else if (orderType == GameMessage::MSG_DO_ATTACK_OBJECT)
        {
            orderMessage->appendObjectIDArgument(attackTarget);
        }
        else if (orderType == GameMessage::MSG_QUEUE_UNIT_CREATE)
        {
            // The producer is taken from the selection above; append the template
            // id then the reserved production id (ControlBarCommandProcessing).
            orderMessage->appendIntegerArgument(orderTemplateID);
            orderMessage->appendIntegerArgument(orderProductionID);
        }
        else if (orderType == GameMessage::MSG_DOZER_CONSTRUCT)
        {
            // Template id, world location, then facing angle -- the order
            // PlaceEventTranslator uses for MSG_DOZER_CONSTRUCT.
            orderMessage->appendIntegerArgument(orderTemplateID);
            orderMessage->appendLocationArgument(location);
            orderMessage->appendRealArgument(orderAngle);
        }
        list->appendMessage(orderMessage);
    }

    if (selectMessage == nullptr || orderMessage == nullptr)
    {
        // delete of the list destroys whatever was attached to it.
        delete list;
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }

    // Run the command through the same entry point the network command list
    // uses. The messages are owned by the list, so it is destroyed afterwards.
    TheGameLogic->processCommandList(list);
    delete list;

    snprintf(out, outSize, "{\"ok\":true,\"issued\":%d}", acceptedCount);
}

void BridgeServer::shutdown()
{
    if (!m_initialized)
        return;

    for (int i = 0; i < BRIDGE_MAX_CLIENTS; ++i)
        closeClient(i);

    if (m_listenSocket != INVALID_SOCKET)
    {
        closesocket(m_listenSocket);
        m_listenSocket = INVALID_SOCKET;
    }

    WSACleanup();
    m_initialized = false;
}
