#include "PreRTS.h"	// This must go first in EVERY cpp file in the GameEngine

#include "GameLogic/System/Bridge/BridgeServer.h"

#include "Common/Player.h"
#include "Common/PlayerList.h"
#include "GameLogic/GameLogic.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// The bridge listens on the loopback interface only, so nothing outside this
// machine can reach it.
static const unsigned short BRIDGE_PORT = 8123;

BridgeServer *TheBridgeServer = nullptr;

namespace
{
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
}

BridgeServer::BridgeServer()
    : m_initialized(false),
      m_listenSocket(INVALID_SOCKET)
{
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; ++i)
    {
        m_clients[i].socket = INVALID_SOCKET;
        m_clients[i].length = 0;
        m_clients[i].buffer[0] = 0;
    }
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
}

void BridgeServer::update()
{
    if (!m_initialized)
        return;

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

void BridgeServer::respond(int index)
{
    Client &client = m_clients[index];

    // Only "GET /state" is served; any other path gets a 404 body.
    Bool isStateRequest =
        strncmp(client.buffer, "GET /state", 10) == 0 &&
        (client.buffer[10] == ' ' || client.buffer[10] == '?' || client.buffer[10] == 0);

    char body[1024];
    if (isStateRequest)
        buildStateJson(body, sizeof(body));
    else
        strcpy(body, "{\"error\":\"not found\"}");

    char response[1280];
    int written = snprintf(response, sizeof(response),
        "HTTP/1.1 %s\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        isStateRequest ? "200 OK" : "404 Not Found",
        (int)strlen(body), body);

    if (written < 0)
        return;

    int length = (written < (int)sizeof(response)) ? written : (int)sizeof(response) - 1;
    sendAll(client.socket, response, length);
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

void BridgeServer::buildStateJson(char *out, int outSize)
{
    // Before a match is loaded the game singletons may be null.
    if (ThePlayerList == nullptr || TheGameLogic == nullptr)
    {
        snprintf(out, outSize, "{\"ready\":false}");
        return;
    }

    int length = 0;
    appendFormat(out, outSize, length, "{\"ready\":true,\"paused\":%s,\"objects\":%u,\"players\":[",
        TheGameLogic->isGamePaused() ? "true" : "false",
        (unsigned int)TheGameLogic->getObjectCount());

    Int playerCount = ThePlayerList->getPlayerCount();
    for (Int i = 0; i < playerCount; ++i)
    {
        Player *player = ThePlayerList->getNthPlayer(i);
        UnsignedInt money = 0;
        if (player != nullptr && player->getMoney() != nullptr)
            money = player->getMoney()->countMoney();

        appendFormat(out, outSize, length, "%s{\"i\":%d,\"money\":%u}",
            (i > 0) ? "," : "", (int)i, (unsigned int)money);
    }

    appendFormat(out, outSize, length, "]}");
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
