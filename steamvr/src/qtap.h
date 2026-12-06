#pragma once
#include <openvr_driver.h>

namespace nice_touch {
// Diagnostic: log controller block-queue traffic when /tmp/qtap/enable exists.
void QtapInstall(vr::IVRDriverContext *context);
void QtapRemove();
}
