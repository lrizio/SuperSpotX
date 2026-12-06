// Browser UI: a small web server on port 80 (single-page app, gzip-compressed, no external resources) with a JSON API,
// and the read-only /m5status.php endpoint that ShackDash polls. Call begin() in setup() and service() in loop().
#pragma once
#include <Arduino.h>
namespace webui {
void begin();
void service(uint32_t now);
void resetLogin();                 // forget the saved web login (serial command W)
}
