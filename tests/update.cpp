#include "../app/update.h"

#include <cassert>

using namespace nt;

int main() {
    assert(newer_version("1.0.1", "1.0.0"));
    assert(newer_version("v1.1", "1.0.9"));
    assert(newer_version("1.10.0", "1.9.0"));
    assert(newer_version("2", "1.99.99"));
    assert(!newer_version("1.0.0", "1.0.0"));
    assert(!newer_version("1.0", "1.0.0"));
    assert(!newer_version("1.0.0", "1.0.1"));
    assert(!newer_version("1.1.0-rc1", "1.0.0"));
    assert(!newer_version("1.1.0", "dev-0123456789ab"));
    assert(!newer_version("1.1.0", ""));
    assert(!newer_version("1..0", "1.0"));
    assert(newer_version("1.0.1\n", " 1.0.0\n"));
    assert(safe_tag("1.0.0") && safe_tag("v1.2-beta_3"));
    assert(!safe_tag("") && !safe_tag("-x") && !safe_tag("../x") && !safe_tag("1.0 0") && !safe_tag("a/b"));
}
