#pragma once

// Call synchronously after readback with a validated, pitch*height-byte ARGB
// guest surface. KZ_CAPTURE_DIR saves up to eight frames per process starting
// at KZ_CAPTURE_START and spaced by KZ_CAPTURE_STEP (both default to 1).
bool mvk_capture_pending();
void mvk_capture_frame(const unsigned char* data, unsigned pitch, unsigned width, unsigned height);
