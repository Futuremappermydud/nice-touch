#include "common.h"

#include <dlfcn.h>

using namespace nt;

namespace {
template<class T> T method(void* object, size_t slot) {
    return reinterpret_cast<T>((*static_cast<void***>(object))[slot]);
}
using Cleanup = void (*)(void*);

class SteamVr {
    std::unique_ptr<void, int (*)(void*)> library{dlopen("/opt/steamvr/bin/linuxarm64/vrclient.so", RTLD_NOW), dlclose};
    void* core = nullptr;
public:
    SteamVr() {
        require(bool(library), "could not load vrclient.so");
        using Factory = void* (*)(const char*, int*);
        auto factory = reinterpret_cast<Factory>(dlsym(library.get(), "VRClientCoreFactory"));
        require(factory, "SteamVR has no client factory");
        int error = 0;
        core = factory("IVRClientCore_003", &error);
        require(core, "SteamVR has no IVRClientCore_003: " + std::to_string(error));
        auto init = method<int (*)(void*, int, const char*)>(core, 0);
        const auto result = init(core, 3, nullptr);  // Background application: do not start SteamVR.
        require(result == 0, "could not join SteamVR: " + std::to_string(result));
    }
    ~SteamVr() { method<Cleanup>(core, 1)(core); }
    void* interface(const char* name) {
        int error = 0;
        auto get = method<void* (*)(void*, const char*, int*)>(core, 3);
        auto* result = get(core, name, &error);
        require(result, std::string("SteamVR has no ") + name + ": " + std::to_string(error));
        return result;
    }
};

void power_off(SteamVr& vr, const std::vector<uint32_t>& indices) {
    auto* panel = vr.interface("IVRControlPanel_006");
    auto call = method<void (*)(void*, uint32_t)>(panel, 12);
    const auto* code = reinterpret_cast<const uint32_t*>(call);
    require(code[0] == 0xd1002000 && (code[1] & 0xfc000000) == 0x14000000,
            "SteamVR power-off thunk changed");
    int32_t offset = code[1] & 0x03ffffff;
    if (offset & 0x02000000) offset -= 0x04000000;
    const auto* target = code + 1 + offset;
    require(std::find(target, target + 64, 0x52800e01u) != target + 64, "SteamVR power-off message changed");
    for (auto index : indices) call(panel, index);
}

struct Pose {
    float matrix[12], velocity[3], angular_velocity[3];
    int result;
    bool valid, connected;
};
static_assert(sizeof(Pose) == 80);
void motion(SteamVr& vr, double period) {
    auto* system = vr.interface("IVRSystem_026");
    auto poses = method<void (*)(void*, int, float, Pose*, uint32_t)>(system, 12);
    const auto* code = reinterpret_cast<const uint32_t*>(poses);
    require(code[0] == 0xf9400005 && code[2] == 0xf940fca5 && code[3] == 0xaa0503f0
            && code[4] == 0xd61f0200, "SteamVR pose call changed");
    while (std::cout) {
        std::array<Pose, 64> values{};
        poses(system, 1, 0, values.data(), values.size());
        Json devices = Json::array();
        for (size_t i = 0; i < values.size(); ++i) {
            const auto& pose = values[i];
            if (!pose.connected) continue;
            const auto& v = pose.velocity;
            const auto& w = pose.angular_velocity;
            // -1 marks an untracked device: its motion is unknown, not resting.
            devices.push_back({i, pose.valid ? std::hypot(v[0], v[1], v[2]) : -1,
                                  pose.valid ? std::hypot(w[0], w[1], w[2]) : -1});
        }
        std::cout << devices.dump() << std::endl;
        sleep(period);
    }
}
}

int main(int argc, char** argv) {
    try {
        const std::string action = argc > 1 ? argv[1] : "--help";
        if (action == "--help") {
            log("Usage: nice-touch-vr power-off INDEX... | motion [SECONDS]");
            return 0;
        }
        if (action == "power-off") {
            std::vector<uint32_t> indices;
            for (int i = 2; i < argc; ++i) {
                size_t end;
                auto index = std::stoul(argv[i], &end);
                require(end == std::strlen(argv[i]) && index > 0 && index < 64, "invalid SteamVR device index");
                indices.push_back(index);
            }
            require(!indices.empty(), "power-off needs at least one device index");
            SteamVr vr;
            power_off(vr, indices);
        } else if (action == "motion") {
            const double period = argc > 2 ? std::stod(argv[2]) : .05;
            require(std::isfinite(period) && period > 0, "invalid motion sampling period");
            SteamVr vr;
            motion(vr, period);
        } else {
            throw std::runtime_error("unknown SteamVR command " + action);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
