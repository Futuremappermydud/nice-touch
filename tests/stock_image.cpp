// Runs app/stock_image.h on Roy firmware images: SteamVR's .hex files, or flat binaries from 0.
// Valve's firmware isn't in the repository: `make check` passes the images in quest-extract/
// when they are there. The flat roy_dongle_fw.bin there is the stock build the probe was
// first written against, and must give its known addresses.
#include "../app/stock_image.h"
#include <cassert>

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const nt::fs::path path = argv[i];
        const auto text = nt::contents(path);
        const auto image = path.extension() == ".hex" ? nt::stock_image::from_intel_hex(text) : nt::Bytes(text.begin(), text.end());
        const auto layout = nt::stock_image::discover(image);
        std::cout << path.string() << ": open 0x" << nt::hex(layout.open) << " request 0x" << nt::hex(layout.request)
                  << " close 0x" << nt::hex(layout.close) << " count_set 0x" << nt::hex(layout.count_set)
                  << " sessions 0x" << nt::hex(layout.session_table) << " heap 0x" << nt::hex(layout.heap_base)
                  << " (used at 0x" << nt::hex(layout.heap_used) << ") kernel 0x" << nt::hex(layout.kernel)
                  << " swap_return 0x" << nt::hex(layout.swap_return) << '\n';
        if (path.stem() == "roy_dongle_fw" && text.size() == 0x3a32c) { // the inspected stock .bin
            assert(layout.open == 0x10580 && layout.request == 0x18948 && layout.close == 0x189be);
            assert(layout.count_set == 0x18a00 && layout.session_table == 0x200003b0);
            assert(layout.heap_used == 0x2000dbec && layout.heap_base == 0x2001d090);
            assert(layout.kernel == 0x200106f4 && layout.swap_return == 0x2051c);
        }
    }
}
