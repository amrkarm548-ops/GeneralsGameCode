#pragma once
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
    bool m_initialized;
};
extern BridgeServer *TheBridgeServer;
