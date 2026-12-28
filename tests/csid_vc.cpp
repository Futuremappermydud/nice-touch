#include "../tracking/csid_vc.h"

#include <cassert>

using namespace csid_vc;

namespace {

constexpr uint32_t kRdi0 = 0x802af260;  // enabled, VC 0, RAW8 (0x2a), DT_ID 0
constexpr uint32_t kRdi1 = 0x882af260;  // enabled, VC 0, RAW8 (0x2a), DT_ID 1 (kernel 7.2 bug)
constexpr uint32_t kMeta = 0x88121040;  // enabled, VC 0, embedded (0x12)
constexpr uint32_t kRaw10 = 0x802bf260; // enabled, VC 0, RAW10 (0x2b)

constexpr uint32_t WithVc(uint32_t cfg0, unsigned vc) { return (cfg0 & ~kVcMask) | (vc << kVcShift); }

void duplicate_rdi1_gets_vc1() {
    State in{kRdi0, kRdi1, 0, 0}, out{};
    assert(Fix(in, out) == (1u << 1));
    assert(out[0] == kRdi0);
    assert(out[1] == 0x886af260);
    assert(Vc(out[1]) == 1);
    assert(Describe(in, out, 1u << 1) == "RDI1 VC 0->1");
    assert(Watch(out) == (1u << 1));
}

void automatic_writes_only_for_upper_pair() {
    State out{};
    assert(FixUpper({kRdi0, kRdi1, 0, 0}, out) == 2 && out[1] == WithVc(kRdi1, 1));
    for (State state : {State{kRaw10, kRaw10, 0, 0}, State{kMeta, kMeta, 0, 0},
                        State{kRdi0, kRdi1, kRdi1, 0}, State{kRdi0, kRdi1, WithVc(kRdi1, 1), 0},
                        State{kRdi0, WithVc(kRdi1, 1), 0, 0}, State{0, kRdi0, kRdi1, 0}}) {
        assert(!FixUpper(state, out) && out == state);
    }
}

void distinct_vc_or_dt_unchanged() {
    State fixed{kRdi0, WithVc(kRdi1, 1), 0, 0}, out{};
    assert(Fix(fixed, out) == 0);
    assert(Watch(fixed) == (1u << 1));

    // Passthrough cameras: RAW10 + embedded metadata share VC 0 but differ in DT.
    State passthrough{kRaw10, kMeta, 0, 0};
    assert(Fix(passthrough, out) == 0);
    assert(Watch(passthrough) == 0);
}

void disabled_rdi_ignored() {
    State off0{kRdi0 & ~kEn, kRdi1, 0, 0}, out{};
    assert(Fix(off0, out) == 0);
    assert(Watch(off0) == 0);

    State off1{kRdi0, kRdi1 & ~kEn, 0, 0};
    assert(Fix(off1, out) == 0);
    assert(Watch(off1) == 0);
}

void three_rdis_and_collision_avoidance() {
    State triple{kRdi0, kRdi1, kRdi1, 0}, out{};
    assert(Fix(triple, out) == ((1u << 1) | (1u << 2)));
    assert(Vc(out[1]) == 1 && Vc(out[2]) == 2);
    assert(Watch(out) == ((1u << 1) | (1u << 2)));

    // Do not reassign RDI1 onto VC 1 if RDI2 already takes VC 1 with the same DT.
    State taken{kRdi0, kRdi1, WithVc(kRdi1, 1), 0};
    assert(Fix(taken, out) == 0);
    assert(out[1] == kRdi1);
}

}  // namespace

int main() {
    duplicate_rdi1_gets_vc1();
    automatic_writes_only_for_upper_pair();
    distinct_vc_or_dt_unchanged();
    disabled_rdi_ignored();
    three_rdis_and_collision_avoidance();
}
