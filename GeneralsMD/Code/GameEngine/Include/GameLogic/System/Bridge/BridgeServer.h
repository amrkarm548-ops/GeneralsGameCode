#pragma once

// Winsock 1.1 header only. The engine's PreRTS.h already pulls in windows.h
// (which includes this), so the include below is a guarded no-op that keeps the
// socket types (SOCKET, fd_set, sockaddr_in) visible here without dragging in
// winsock2.h, which conflicts with the v1.1 header the engine already uses.
#include <winsock.h>

// Forward declaration only: computePops() takes a Player*, and this header is
// pulled in before (or independently of) the engine's Player definition, so the
// full class is never needed here. VC6-safe.
class Player;

// Work limits for the bridge. They live at namespace scope rather than nested
// in the class so that the Client struct below can size its buffer without
// tripping the older compilers this project still builds with.
enum BridgeLimits
{
    BRIDGE_MAX_CLIENTS    = 4,           // concurrent clients we will hold
    BRIDGE_REQUEST_LIMIT  = 1024,        // max bytes of a request we accumulate
    BRIDGE_READ_CHUNK     = 256,         // bytes read from one socket per frame
    BRIDGE_ORDER_VALUE    = 1024,        // max bytes of a single /order query value
    BRIDGE_MAX_ORDER_IDS  = 64,          // max unit ids accepted by one /order request

    BRIDGE_CACHE_INTERVAL = 6,           // logic frames between /state cache rebuilds
    BRIDGE_MAX_OBJECTS    = 4000,        // cap on objects emitted per /state response
    BRIDGE_EVENT_CAPACITY = 256,         // ring buffer capacity for /events
    BRIDGE_STATE_BYTES    = 512 * 1024,  // cached /state response body
    BRIDGE_EVENTS_BYTES   = 64 * 1024,   // scratch buffer for a /events response body
    BRIDGE_ORDER_BYTES    = 48 * 1024,   // scratch buffer for a /order response body
    BRIDGE_SEND_BUFFER    = 1024 * 1024  // SO_SNDBUF we ask for, so a large body flushes
};

// Event kinds reported by /events. Kept at namespace scope so the older
// compilers never have to reach an enumerator nested inside a class or struct.
enum BridgeEventKind
{
    BRIDGE_EVENT_CREATED   = 0,
    BRIDGE_EVENT_DESTROYED = 1,
    BRIDGE_EVENT_DAMAGED   = 2
};

// One recorded gameplay event. Plain C types only: this header is included
// before the engine types exist, so it must not name Int/Real/UnsignedInt.
struct BridgeEvent
{
    unsigned int seq;         // monotonic sequence number (starts at 1)
    unsigned int tick;        // logic frame the event was observed on
    int          kind;        // BridgeEventKind
    int          id;          // ObjectID
    float        x;           // last known position
    float        y;
    float        hp;          // last known health ratio, 0..1
    int          by;          // attacker ObjectID, or -1 when unknown
    char         type[48];    // object template name, sanitised to ASCII
    char         byType[48];  // attacker template name, empty when unknown
};

// The derived "population / housing" summary. The engine has no population
// concept, so every field here is DERIVED from objects that actually exist (see
// BridgeServer::computePops and notes/plan-economy-report.md). Plain C types
// only, at namespace scope, so the older compilers never reach inside the class.
struct BridgePops
{
    int workers;     // owned mobile builders (the engine's own KINDOF_DOZER)
    int houses;      // owned structures that are NOT in this faction's build list
    int civilians;   // owned infantry with no weapon and not flagged can-attack
    int housing;     // DERIVED capacity: houses * BRIDGE_HOUSING_PER_HOUSE (our model)
    int idle;        // owned mobile units whose AI state is categorised "idle"
    int buildings;   // plain owned count of KINDOF_STRUCTURE objects
    int units;       // plain owned count of non-structure, non-projectile objects
};

// A small, non-blocking loopback TCP listener that exposes basic game state as
// JSON to external tools. It runs inside the game frame (no threads), so every
// socket call is non-blocking and update() never waits on the network.
class BridgeServer
{
public:
    BridgeServer();
    ~BridgeServer();

    void init();
    void update();
    void shutdown();

    static void createBridgeServer();

private:
    struct Client
    {
        SOCKET socket;
        char   buffer[BRIDGE_REQUEST_LIMIT + 1];
        int    length;                // bytes currently in buffer
    };

    void acceptClients();
    void readClient(int index);
    void respond(int index);
    void closeClient(int index);
    void sendAll(SOCKET socket, const char *data, int length);
    void sendResponse(SOCKET socket, const char *status, const char *body, int bodyLength);

    // Set the player whose fog of war /state and /events respect. Changing it
    // drops the previous-frame snapshot so no stale event leaks across players.
    void setObservedPlayer(int playerIndex);

    // Rebuild the cached /state body and append the new gameplay events. Called
    // on the BRIDGE_CACHE_INTERVAL cadence, never per frame.
    void refreshCache();

    void buildStateJson(char *out, int outSize);
    void buildEventsJson(const char *query, int queryLength, char *out, int outSize);
    void pushEvent(int kind, int id, float x, float y, float hp, const char *type, int by, const char *byType, unsigned int tick);
    void handleOrder(const char *query, int queryLength, char *out, int outSize);

    // Fill out with the derived population / housing summary for one player.
    // It walks the live object list once; it allocates nothing and is bounded.
    // Shared by the k=pops order and the additive /state "pops" key so the two
    // can never disagree.
    void computePops(Player *player, BridgePops &out);

    bool   m_initialized;
    SOCKET m_listenSocket;
    Client m_clients[BRIDGE_MAX_CLIENTS];

    // Cached /state body. It is rebuilt only every BRIDGE_CACHE_INTERVAL frames
    // so the per-frame cost of the bridge is a handful of socket checks.
    char         m_stateCache[BRIDGE_STATE_BYTES];
    int          m_stateCacheLength;
    unsigned int m_lastCacheFrame;
    bool         m_cacheValid;
    int          m_observedPlayer;          // whose fog filters own / enemy_known

    // Ring buffer of gameplay events plus the scratch buffer a /events reply is
    // assembled in (kept off the stack: a reply can be tens of kilobytes).
    char        m_eventsBuffer[BRIDGE_EVENTS_BYTES];

    // Scratch buffer a /order reply is assembled in. It is a member (not a stack
    // local) because a k=scan reply can hold hundreds of points.
    char        m_orderBuffer[BRIDGE_ORDER_BYTES];
    BridgeEvent m_events[BRIDGE_EVENT_CAPACITY];
    int         m_eventCount;               // live events, <= BRIDGE_EVENT_CAPACITY
    int         m_eventWrite;               // next ring slot to overwrite
    unsigned int m_nextEventSeq;            // monotonic sequence for the next event
};

extern BridgeServer *TheBridgeServer;
