#include "GameLogic/System/Bridge/BridgeServer.h"

BridgeServer *TheBridgeServer = nullptr;

BridgeServer::BridgeServer() : m_initialized(false) {}
BridgeServer::~BridgeServer() {}

void BridgeServer::createBridgeServer()
{
    TheBridgeServer = new BridgeServer();
}

void BridgeServer::init()   { m_initialized = true; }
void BridgeServer::update() { /* Task 2: requires the game running */ }
void BridgeServer::shutdown() { m_initialized = false; }
