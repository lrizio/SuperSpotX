// Glass-style button faces. Each face (size + colour) is computed when it is first drawn, into a PSRAM picture that is then reused;
// the least recently used ones are dropped when the pictures reach their memory budget. A button stays one LVGL object: the picture
// is painted from its draw event, and a pressed button is the same picture with a dark layer over it.
#pragma once
#include <lvgl.h>
#include <stdint.h>

namespace glass {
// The picture for a w x h face of the given base colour (0xRRGGBB); nullptr if there is no room (the caller draws a plain face).
// Call from the LVGL task, or with the display lock held.
const lv_image_dsc_t* face(int w, int h, uint32_t rgb);
int radius(int w, int h);                 // the corner radius of a face, for the layer drawn over a pressed one
}
