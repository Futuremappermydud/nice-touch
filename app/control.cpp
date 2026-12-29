#include "control.h"

#include <poll.h>

namespace nt {
LocalSocket::LocalSocket(const char* name, int type) : path(runtime_dir() / name) {
    fs::create_directories(path.parent_path());
    const auto address = unix_address(path);
    socket.reset(::socket(AF_UNIX, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    check(socket.get(), "open local socket");
    fs::remove(path);
    check(bind(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)), "bind " + path.string());
    try {
        check(chmod(path.c_str(), 0600), "chmod " + path.string());
        if (type == SOCK_STREAM) check(listen(socket.get(), 16), "listen " + path.string());
    } catch (...) {
        unlink(path.c_str());
        throw;
    }
}
LocalSocket::~LocalSocket() { unlink(path.c_str()); }

Control::Control() : worker(&Control::run, this) {}
Control::~Control() {
    shutdown(listener.socket.get(), SHUT_RDWR);
    worker.join();
}
void Control::publish(const Json& value) {
    std::lock_guard lock(mutex);
    status = value;
}
std::vector<Json> Control::drain() {
    std::lock_guard lock(mutex);
    return std::exchange(commands, {});
}
Json Control::reply(const Json& request) {
    const auto cmd = request.at("cmd").get<std::string>();
    std::lock_guard lock(mutex);
    if (cmd == "status") return {{"ok", true}, {"status", status}};
    if (cmd == "mode") require(mode_name(request.at("mode").get<std::string>()), "mode must be one of auto, frame, quest");
    else if (cmd == "use") require(pair_name(request.at("pair").get<std::string>()), "pair must be frame or quest");
    else if (cmd == "pairing") {
        const auto action = request.at("action").get<std::string>();
        require(action == "start" || action == "cancel" || action == "dismiss", "action must be start, cancel or dismiss");
        const auto device = request.value("device", "touch");
        require(device == "touch" || device == "stylus", "device must be touch or stylus");
    }
    else throw std::runtime_error("unknown command " + cmd);
    require(commands.size() < 1024, "too many pending commands");
    commands.push_back(request);
    return {{"ok", true}};
}
void Control::run() {
    struct Client { Fd fd; std::string input, output; double deadline; };
    std::vector<Client> clients;
    for (;;) {
        std::vector<pollfd> ready{{listener.socket.get(), POLLIN, 0}};
        for (const auto& client : clients)
            ready.push_back({client.fd.get(), static_cast<short>(client.output.empty() ? POLLIN : POLLOUT), 0});
        if (poll(ready.data(), ready.size(), 250) < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (ready[0].revents & (POLLHUP | POLLERR | POLLNVAL)) return;
        for (size_t i = clients.size(); i > 0; --i) {
            auto& client = clients[i - 1];
            const auto events = ready[i].revents;
            bool remove = now() >= client.deadline || (events & (POLLERR | POLLNVAL));
            if (!remove && (events & POLLOUT)) {
                const auto sent = send(client.fd.get(), client.output.data(), client.output.size(), MSG_NOSIGNAL);
                if (sent > 0) client.output.erase(0, sent);
                else if (errno != EAGAIN && errno != EINTR) remove = true;
            }
            if (!remove && (events & (POLLIN | POLLHUP))) {
                char bytes[4096];
                const auto received = ::read(client.fd.get(), bytes, sizeof(bytes));
                if (received > 0) {
                    client.input.append(bytes, received);
                    client.deadline = now() + 30;
                } else if (!received || (errno != EAGAIN && errno != EINTR)) remove = true;
            }
            if (!remove && client.output.empty()) {
                const auto end = client.input.find('\n');
                if (end != std::string::npos) {
                    try { client.output = reply(Json::parse(client.input.substr(0, end))).dump() + "\n"; }
                    catch (const std::exception& error) {
                        client.output = Json{{"ok", false}, {"error", error.what()}}.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n";
                    }
                    client.input.erase(0, end + 1);
                }
            }
            if (remove || client.input.size() > 65536) clients.erase(clients.begin() + i - 1);
        }
        if (ready[0].revents & POLLIN) {
            Fd client(accept4(listener.socket.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
            if (client.get() >= 0 && clients.size() < 32) clients.push_back({std::move(client), {}, {}, now() + 30});
        }
    }
}
}
