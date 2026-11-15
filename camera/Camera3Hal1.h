#pragma once

#include <hardware/camera.h>
#include <hardware/camera3.h>
#include <system/camera_metadata.h>

namespace a3cam {

// Opens the wrapped Camera1 device for camera_id through the wrapper's own
// path, so its parameter fixups, HDR and Samsung handshake stay in effect.
using Hal1OpenFn = int (*)(const hw_module_t *module, int camera_id, camera_device_t **out);

// True when the rear camera should be exposed as a camera3 device.
bool hal3Enabled(int camera_id);

// Static characteristics of the rear camera (owned, never freed).
const camera_metadata_t *rearStaticInfo();

// Creates a camera3 device on top of the HAL1 device returned by open.
int openCamera3(const hw_module_t *module, int camera_id, Hal1OpenFn open, hw_device_t **device);

}  // namespace a3cam
