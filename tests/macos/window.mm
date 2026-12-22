// The preview cooperatively polls window_closing() between presentations.
#include "macos/window.h"

void show_window(void (*render)(void*,bool), bool test) {
    run_metal_window([=](void* layer) { render(layer, test); }, false);
}

void resize_test_window() {
    resize_metal_window(768,432);
}
