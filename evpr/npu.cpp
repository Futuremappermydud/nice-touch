#include "npu.h"

#include "hxfg.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <stdexcept>
#include <vector>

namespace evpr {

namespace {

using Bytes = std::vector<uint8_t>;

constexpr uint32_t kMagic = 0x31425848u;  // "HXB1"
constexpr uint32_t kProtocolVersion = 1;
constexpr size_t kMaxPayload = 64u << 20;
constexpr size_t kMaxCount = 16;
constexpr size_t kMaxFramePayload = 128u << 20;

enum Type : uint32_t {
    kOpen = 1,
    kOpened = 2,
    kError = 3,
    kSubmit = 4,
    kResult = 5,
    kClose = 6,
    kRegister = 9,
    kRegistered = 10,
    kHello = 11,
    kWelcome = 12,
    kStatus = 13,
    kStatusReply = 14,
};

enum Status : uint32_t {
    kOk = 0,
    kReplaced = 1,
    kExpired = 2,
    kErr = 3,
    kBusy = 4,
};

enum Mode : uint32_t {
    kExclusive = 0,
    kGuest = 1,
    kReference = 2,
};

struct Header {
    uint32_t magic, type, stream, count;
    uint64_t ticket, value;
};
static_assert(sizeof(Header) == 32);

struct PartView {
    const void *data;
    size_t bytes;
};

struct Frame {
    Header h{};
    std::vector<Bytes> parts;
};

struct BrokerResult {
    Status status = kErr;
    double queue_ms = 0, run_ms = 0, dsp_ms = 0;
    std::string error;
    std::vector<Bytes> outputs;
};

struct BrokerStatus {
    uint32_t protocol_version = 0;
    Mode mode = kExclusive;
    bool available = false;
    bool device_held = false;
    std::string error;
};

const char *StatusName(Status s) {
    switch (s) {
        case kOk: return "ok";
        case kReplaced: return "replaced";
        case kExpired: return "expired";
        case kErr: return "error";
        case kBusy: return "busy";
    }
    return "unknown";
}

const char *ModeName(Mode m) {
    switch (m) {
        case kExclusive: return "exclusive";
        case kGuest: return "guest";
        case kReference: return "reference";
    }
    return "unknown";
}

template <class T>
void Put(Bytes &out, T v) {
    const size_t at = out.size();
    out.resize(at + sizeof(T));
    std::memcpy(out.data() + at, &v, sizeof(T));
}

template <class T>
T Take(const Bytes &in, size_t &at) {
    if (at + sizeof(T) > in.size()) throw std::runtime_error("EVPR broker: truncated payload");
    T v;
    std::memcpy(&v, in.data() + at, sizeof(T));
    at += sizeof(T);
    return v;
}

Bytes ReadFile(const std::string &path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) throw std::runtime_error("EVPR: can't read " + path);
    Bytes b(size_t(f.tellg()));
    f.seekg(0);
    if (!b.empty() && !f.read(reinterpret_cast<char *>(b.data()), std::streamsize(b.size())))
        throw std::runtime_error("EVPR: can't read " + path);
    return b;
}

bool IsSocket(const std::string &path) {
    struct stat st{};
    return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
}

class HxbClient {
public:
    explicit HxbClient(const std::string &socket_path) {
        sockaddr_un addr{};
        if (socket_path.size() >= sizeof(addr.sun_path)) throw std::runtime_error("EVPR: broker socket path too long");
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, socket_path.c_str(), socket_path.size() + 1);
        fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd_ < 0) throw std::runtime_error("EVPR: cannot create broker socket");
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        // A wedged daemon must not strand the live worker inside recv() or send().
        const timeval timeout{5, 0};
        if (setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) ||
            setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout)) {
            ::close(fd_);
            throw std::runtime_error("EVPR: cannot set broker timeout");
        }
        if (::connect(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof addr) < 0) {
            const int err = errno;
            ::close(fd_);
            fd_ = -1;
            throw std::runtime_error("EVPR: cannot connect to broker at " + socket_path + ": " + std::strerror(err));
        }
    }

    ~HxbClient() {
        if (fd_ >= 0) ::close(fd_);
    }

    HxbClient(const HxbClient &) = delete;
    HxbClient &operator=(const HxbClient &) = delete;

    uint32_t Hello(const std::string &name) {
        const uint64_t req = next_ticket_++;
        PartView part{name.data(), name.size()};
        Send(kHello, 0, req, kProtocolVersion, name.empty() ? nullptr : &part, name.empty() ? 0 : 1);
        const Frame f = WaitReply(req);
        if (f.h.type != kWelcome) throw std::runtime_error("EVPR: malformed broker WELCOME");
        return uint32_t(f.h.value);
    }

    BrokerStatus GetStatus() {
        const uint64_t req = next_ticket_++;
        Send(kStatus, 0, req, 0, nullptr, 0);
        const Frame f = WaitReply(req);
        if (f.h.type != kStatusReply || f.parts.size() != 3)
            throw std::runtime_error("EVPR: malformed broker STATUS_REPLY");
        BrokerStatus st;
        size_t at = 0;
        st.protocol_version = Take<uint32_t>(f.parts[0], at);
        st.mode = Mode(Take<uint32_t>(f.parts[0], at));
        const uint32_t flags = Take<uint32_t>(f.parts[0], at);
        st.available = (flags & 1u) != 0;
        st.device_held = (flags & 2u) != 0;
        st.error.assign(f.parts[1].begin(), f.parts[1].end());
        return st;
    }

    std::string RegisterGraph(const Bytes &image, const Bytes &constants) {
        const uint64_t req = next_ticket_++;
        PartView parts[2] = {{image.data(), image.size()}, {constants.data(), constants.size()}};
        Send(kRegister, 0, req, 0, parts, 2);
        const Frame f = WaitReply(req);
        if (f.h.type != kRegistered || f.parts.size() != 1)
            throw std::runtime_error("EVPR: malformed broker REGISTERED reply");
        return std::string(f.parts[0].begin(), f.parts[0].end());
    }

    struct Stream {
        uint32_t id = 0;
        std::vector<size_t> input_bytes, output_bytes;
    };

    Stream Open(const std::string &graph, uint32_t cls, bool latest_only, double period_ms, double deadline_ms,
                double cost_hint_ms) {
        Bytes rec;
        Put<uint32_t>(rec, cls);
        Put<uint32_t>(rec, latest_only ? 1u : 0u);
        Put<double>(rec, period_ms);
        Put<double>(rec, deadline_ms);
        Put<double>(rec, cost_hint_ms);
        const uint64_t req = next_ticket_++;
        PartView parts[2] = {{graph.data(), graph.size()}, {rec.data(), rec.size()}};
        Send(kOpen, 0, req, 0, parts, 2);
        const Frame f = WaitReply(req);
        if (f.h.type != kOpened || f.parts.size() != 1) throw std::runtime_error("EVPR: malformed broker OPENED");
        Stream s;
        s.id = f.h.stream;
        size_t at = 0;
        const uint32_t nin = Take<uint32_t>(f.parts[0], at);
        const uint32_t nout = Take<uint32_t>(f.parts[0], at);
        if (nin > kMaxCount || nout > kMaxCount) throw std::runtime_error("EVPR: invalid broker I/O counts");
        s.input_bytes.reserve(nin);
        s.output_bytes.reserve(nout);
        for (uint32_t i = 0; i < nin; ++i) s.input_bytes.push_back(size_t(Take<uint64_t>(f.parts[0], at)));
        for (uint32_t i = 0; i < nout; ++i) s.output_bytes.push_back(size_t(Take<uint64_t>(f.parts[0], at)));
        return s;
    }

    void Close(uint32_t stream_id) {
        if (fd_ < 0 || !stream_id) return;
        try {
            Send(kClose, stream_id, 0, 0, nullptr, 0);
        } catch (...) {
        }
    }

    BrokerResult RunJob(uint32_t stream_id, const PartView *inputs, size_t n_inputs) {
        const uint64_t ticket = next_ticket_++;
        Send(kSubmit, stream_id, ticket, 0, inputs, n_inputs);
        auto it = pending_.find(ticket);
        if (it != pending_.end()) {
            BrokerResult r = std::move(it->second);
            pending_.erase(it);
            return r;
        }
        for (;;) {
            Frame f = ReadFrame();
            if (f.h.type != kResult) throw std::runtime_error("EVPR: unexpected broker frame while waiting");
            BrokerResult r = DecodeResult(f);
            if (f.h.ticket == ticket) return r;
            pending_[f.h.ticket] = std::move(r);
        }
    }

private:
    void SendAll(const void *data, size_t n) {
        const auto *p = static_cast<const uint8_t *>(data);
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags |= MSG_NOSIGNAL;
#endif
        while (n > 0) {
            const ssize_t k = ::send(fd_, p, n, flags);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) throw std::runtime_error("EVPR: broker send failed: " + std::string(std::strerror(errno)));
            p += k;
            n -= size_t(k);
        }
    }

    void Send(Type type, uint32_t stream, uint64_t ticket, uint64_t value, const PartView *parts, size_t count) {
        if (count > kMaxCount) throw std::runtime_error("EVPR: too many broker frame parts");
        Header h{kMagic, uint32_t(type), stream, uint32_t(count), ticket, value};
        SendAll(&h, sizeof h);
        for (size_t i = 0; i < count; ++i) {
            const uint64_t len = parts[i].bytes;
            SendAll(&len, sizeof len);
            if (len) SendAll(parts[i].data, size_t(len));
        }
    }

    void RecvAll(void *data, size_t n) {
        auto *p = static_cast<uint8_t *>(data);
        while (n > 0) {
            const ssize_t k = ::recv(fd_, p, n, 0);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) throw std::runtime_error("EVPR: broker connection closed");
            p += k;
            n -= size_t(k);
        }
    }

    Frame ReadFrame() {
        Frame f;
        RecvAll(&f.h, sizeof f.h);
        if (f.h.magic != kMagic || f.h.count > kMaxCount) throw std::runtime_error("EVPR: invalid broker header");
        f.parts.resize(f.h.count);
        size_t total = 0;
        for (uint32_t i = 0; i < f.h.count; ++i) {
            uint64_t len = 0;
            RecvAll(&len, sizeof len);
            if (len > kMaxPayload || total + size_t(len) > kMaxFramePayload)
                throw std::runtime_error("EVPR: broker payload exceeds limit");
            total += size_t(len);
            f.parts[i].resize(size_t(len));
            if (len) RecvAll(f.parts[i].data(), size_t(len));
        }
        return f;
    }

    static BrokerResult DecodeResult(Frame &f) {
        if (f.parts.size() < 2) throw std::runtime_error("EVPR: malformed broker RESULT");
        BrokerResult r;
        r.status = Status(f.h.value);
        size_t at = 0;
        r.queue_ms = Take<double>(f.parts[0], at);
        r.run_ms = Take<double>(f.parts[0], at);
        r.dsp_ms = Take<double>(f.parts[0], at);
        r.error.assign(f.parts[1].begin(), f.parts[1].end());
        r.outputs.reserve(f.parts.size() - 2);
        for (size_t i = 2; i < f.parts.size(); ++i) r.outputs.push_back(std::move(f.parts[i]));
        return r;
    }

    Frame WaitReply(uint64_t req) {
        for (;;) {
            Frame f = ReadFrame();
            if (f.h.type == kResult) {
                pending_[f.h.ticket] = DecodeResult(f);
                continue;
            }
            if (f.h.ticket != req) throw std::runtime_error("EVPR: unexpected broker reply ticket");
            if (f.h.type == kError) {
                const std::string msg = f.parts.empty() ? "" : std::string(f.parts[0].begin(), f.parts[0].end());
                throw std::runtime_error("EVPR broker: " + msg);
            }
            return f;
        }
    }

    int fd_ = -1;
    uint64_t next_ticket_ = 1;
    std::map<uint64_t, BrokerResult> pending_;
};

}  // namespace

std::string DefaultBrokerSocket() {
    if (const char *env = std::getenv("HEXECUTORD_SOCKET")) {
        if (*env && IsSocket(env)) return env;
    }
    const std::string fallback = "/run/hexecutor/hexecutord.sock";
    if (IsSocket(fallback)) return fallback;
    return {};
}

struct NpuModel::Impl {
    Model &model;
    HxbClient client;
    HxbClient::Stream stream;
    Mode broker_mode = kExclusive;
    int split = 0;  // 0 = exclusive full FP16, 7 = conv34..40 U8, 9 = conv34..43 U8
    std::string mode_label;
    Prepared prepared;
    std::vector<uint8_t> views_u8;
    float orientation[12] = {};
    BrokerResult last;
    uint64_t busy_count = 0;

    Impl(Model &m, const std::string &socket) : model(m), client(socket) {}
};

NpuModel::NpuModel(Model &model, const std::string &socket, const std::string &graph, int guest_layers)
    : impl_(new Impl(model, socket)) {
    if (guest_layers != 0 && guest_layers != 7 && guest_layers != 9)
        throw std::runtime_error("EVPR: guest_layers must be 0 (auto), 7 or 9");
    impl_->client.Hello("nice-touch-evpr");
    const BrokerStatus st = impl_->client.GetStatus();
    if (st.protocol_version != kProtocolVersion || (st.mode != kExclusive && st.mode != kGuest && st.mode != kReference))
        throw std::runtime_error("EVPR: unsupported broker protocol or mode");
    if (!st.available)
        throw std::runtime_error("EVPR: broker unavailable" + (st.error.empty() ? "" : ": " + st.error));
    impl_->broker_mode = st.mode;

    const Weights wt = model.Export();
    std::string graph_name;
    const bool use_u8 = guest_layers != 0 || st.mode == kGuest || st.mode == kReference;
    if (!use_u8) {
        WriteHxfg(wt, graph);
        graph_name = impl_->client.RegisterGraph(ReadFile(graph + ".hxfg"), ReadFile(graph + ".bin"));
        impl_->split = 0;
        impl_->mode_label = std::string(ModeName(st.mode)) + "-fp16";
    } else {
        const std::vector<int> candidates = guest_layers ? std::vector<int>{guest_layers} : std::vector<int>{9, 7};
        std::string last_err;
        for (int layers : candidates) {
            const std::string prefix = graph + "-u8-" + std::to_string(layers);
            try {
                WriteGuestU8Hxfg(wt, layers, prefix);
                graph_name = impl_->client.RegisterGraph(ReadFile(prefix + ".hxfg"), ReadFile(prefix + ".bin"));
                impl_->split = layers;
                impl_->mode_label = std::string(ModeName(st.mode)) + "-u8-" + (layers == 9 ? "conv43" : "conv40");
                break;
            } catch (const std::exception &e) {
                last_err = e.what();
            }
        }
        if (graph_name.empty())
            throw std::runtime_error("EVPR: could not register INT8 guest graph: " + last_err);
    }

    // Class::tracking = 0, latest_only = true, sporadic (period_ms = 0), deadline 35 ms, cost_hint 8 ms.
    impl_->stream = impl_->client.Open(graph_name, 0, true, 0.0, 35.0, 8.0);
    const auto &in = impl_->stream.input_bytes, &out = impl_->stream.output_bytes;
    if (impl_->split == 0) {
        const size_t view = size_t(kViewRows) * kViewCols * 4;
        if (in.size() != 5 || in[0] != view || in[1] != view || in[2] != view || in[3] != view || in[4] != 12 * 4 ||
            out.size() != 2 || out[0] != 42 * 4 || out[1] != 42 * 4)
            throw std::runtime_error("EVPR: unexpected FP16 graph I/O for " + graph_name);
    } else {
        const size_t view = size_t(kViewRows) * kViewCols;
        const size_t expected_out = impl_->split == 9 ? size_t(8) * 10 * 300 : size_t(16) * 20 * 1024;
        if (in.size() != 4 || in[0] != view || in[1] != view || in[2] != view || in[3] != view || out.size() != 1 ||
            out[0] != expected_out)
            throw std::runtime_error("EVPR: unexpected INT8 graph I/O for " + graph_name);
    }
}

NpuModel::~NpuModel() {
    if (impl_) impl_->client.Close(impl_->stream.id);
}

std::optional<std::array<Pose, 2>> NpuModel::TryRun(const Inputs &in, Timing *timing) {
    Impl &m = *impl_;
    const auto t0 = std::chrono::steady_clock::now();
    if (m.split == 0) {
        m.model.Prepare(in, m.prepared);
        const size_t view = size_t(kViewRows) * kViewCols;
        PartView parts[5];
        for (int v = 0; v < 4; ++v) parts[v] = {&m.prepared.views[v * view], view * 4};
        parts[4] = {m.prepared.orientation, sizeof m.prepared.orientation};
        m.last = m.client.RunJob(m.stream.id, parts, 5);
    } else {
        m.model.PrepareU8(in, m.views_u8, m.orientation);
        const size_t view = size_t(kViewRows) * kViewCols;
        PartView parts[4];
        for (int v = 0; v < 4; ++v) parts[v] = {&m.views_u8[v * view], view};
        m.last = m.client.RunJob(m.stream.id, parts, 4);
    }

    if (m.last.status == kBusy || m.last.status == kReplaced || m.last.status == kExpired) {
        ++m.busy_count;
        return std::nullopt;
    }
    if (m.last.status != kOk)
        throw std::runtime_error(std::string("EVPR on the CDSP: ") + StatusName(m.last.status) +
                                 (m.last.error.empty() ? "" : ": " + m.last.error));

    const auto t1 = std::chrono::steady_clock::now();
    std::array<Pose, 2> poses{};
    if (m.split == 0) {
        if (m.last.outputs.size() != 2 || m.last.outputs[0].size() != 42 * 4 || m.last.outputs[1].size() != 42 * 4)
            throw std::runtime_error("EVPR: invalid FP16 result size");
        float points[42], stdev[42];
        std::memcpy(points, m.last.outputs[0].data(), sizeof points);
        std::memcpy(stdev, m.last.outputs[1].data(), sizeof stdev);
        poses = Model::Finish(points, stdev);
    } else {
        const size_t expected_out = m.split == 9 ? size_t(8) * 10 * 300 : size_t(16) * 20 * 1024;
        if (m.last.outputs.size() != 1 || m.last.outputs[0].size() != expected_out)
            throw std::runtime_error("EVPR: invalid INT8 result size");
        poses = m.model.RunTail(m.split, m.last.outputs[0].data(), m.orientation);
    }
    const auto t2 = std::chrono::steady_clock::now();
    if (timing) {
        timing->backbone_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        timing->head_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        timing->total_ms = timing->backbone_ms + timing->head_ms;
    }
    return poses;
}

std::array<Pose, 2> NpuModel::Run(const Inputs &in, Timing *timing) {
    auto res = TryRun(in, timing);
    if (!res)
        throw std::runtime_error(std::string("EVPR on the CDSP: ") + StatusName(impl_->last.status) +
                                 (impl_->last.error.empty() ? "" : ": " + impl_->last.error));
    return *res;
}

std::string NpuModel::mode_name() const { return impl_->mode_label; }
int NpuModel::split_layers() const { return impl_->split; }
uint64_t NpuModel::busy_count() const { return impl_->busy_count; }
double NpuModel::queue_ms() const { return impl_->last.queue_ms; }
double NpuModel::run_ms() const { return impl_->last.run_ms; }
double NpuModel::dsp_ms() const { return impl_->last.dsp_ms; }

}  // namespace evpr
