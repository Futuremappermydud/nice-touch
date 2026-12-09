#pragma once
#include <openvr_driver.h>

namespace nice_touch {
// Let driver_cv join the shared XRService controller queues if nice_touch created them first.
// Install after QtapInstall and remove before QtapRemove: both patch the same vtable.
void QueueShareInstall(vr::IVRDriverContext *context);
void QueueShareRemove();
}
