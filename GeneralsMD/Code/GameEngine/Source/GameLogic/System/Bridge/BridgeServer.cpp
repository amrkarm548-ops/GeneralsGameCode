#include "PreRTS.h"	// This must go first in EVERY cpp file in the GameEngine

#include "GameLogic/System/Bridge/BridgeServer.h"

#include "Common/MessageStream.h"
#include "Common/Player.h"
#include "Common/PlayerList.h"
#include "GameLogic/GameLogic.h"
#include "GameLogic/Object.h"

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

    // Only "GET /state" and "GET /order" are served; any other path gets a
    // 404 body.
    Bool isStateRequest =
        strncmp(client.buffer, "GET /state", 10) == 0 &&
        (client.buffer[10] == ' ' || client.buffer[10] == '?' || client.buffer[10] == 0);

    Bool isOrderRequest =
        strncmp(client.buffer, "GET /order", 10) == 0 &&
        (client.buffer[10] == ' ' || client.buffer[10] == '?' || client.buffer[10] == 0);

    char body[1024];
    const char *status = "200 OK";
    if (isStateRequest)
    {
        buildStateJson(body, sizeof(body));
    }
    else if (isOrderRequest)
    {
        // The query, if any, starts right after "GET /order" and is bounded by
        // the space that precedes the HTTP version.
        const char *query = client.buffer + 10;
        int queryLength = 0;
        if (*query == '?')
        {
            ++query;			// skip the '?'
            while (query[queryLength] != 0 && query[queryLength] != ' ' &&
                   query[queryLength] != '\r' && query[queryLength] != '\n')
                ++queryLength;
        }
        handleOrder(query, queryLength, body, sizeof(body));
    }
    else
    {
        strcpy(body, "{\"error\":\"not found\"}");
        status = "404 Not Found";
    }

    char response[1280];
    int written = snprintf(response, sizeof(response),
        "HTTP/1.1 %s\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        status,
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
            orderMessage->appendLocationArgument(location);
        else
            orderMessage->appendObjectIDArgument(attackTarget);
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
