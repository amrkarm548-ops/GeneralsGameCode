#pragma once

// Winsock 1.1 header only. The engine's PreRTS.h already pulls in windows.h
// (which includes this), so the include below is a guarded no-op that keeps the
// socket types (SOCKET, fd_set, sockaddr_in) visible here without dragging in
// winsock2.h, which conflicts with the v1.1 header the engine already uses.
#include <winsock.h>

// Work limits for the bridge. They live at namespace scope rather than nested
// in the class so that the Client struct below can size its buffer without
// tripping the older compilers this project still builds with.
enum BridgeLimits
{
    BRIDGE_MAX_CLIENTS   = 4,     // concurrent clients we will hold
    BRIDGE_REQUEST_LIMIT = 1024,  // max bytes of a request we accumulate
    BRIDGE_READ_CHUNK    = 256,   // bytes read from one socket per frame
    BRIDGE_ORDER_VALUE   = 1024,  // max bytes of a single /order query value
    BRIDGE_MAX_ORDER_IDS = 64     // max unit ids accepted by one /order request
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
    void buildStateJson(char *out, int outSize);
    void handleOrder(const char *query, int queryLength, char *out, int outSize);

    bool   m_initialized;
    SOCKET m_listenSocket;
    Client m_clients[BRIDGE_MAX_CLIENTS];
};

extern BridgeServer *TheBridgeServer;
