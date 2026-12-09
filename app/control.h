#pragma once
#include "modes.h"
#include <mutex>

namespace nt {
class LocalSocket {
    fs::path path;
public:
    Fd socket;
    LocalSocket(const char* name, int type);
    ~LocalSocket();
};
class Control {
    LocalSocket listener{"control.sock", SOCK_STREAM};
    std::mutex mutex;
    Json status = Json::object();
    std::vector<Json> commands;
    std::thread worker;
    void run();
    Json reply(const Json& request);
public:
    Control();
    ~Control();
    void publish(const Json& value);
    std::vector<Json> drain();
};
}
