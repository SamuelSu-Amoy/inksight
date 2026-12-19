#ifndef DASH_EPD_JD79665_H
#define DASH_EPD_JD79665_H

#include <Arduino.h>

// 5.83" 648x480 四色 (黑/白/黄/红) JD79665
// 2bpp: 00=black, 01=white, 10=yellow, 11=red
void epdDisplay2bpp(const uint8_t *image2bpp);

#endif
