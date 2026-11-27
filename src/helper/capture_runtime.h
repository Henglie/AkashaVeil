// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "helper/capture_protocol.h"
#include <memory>
#include <vector>

namespace av::capture_hook {
extern State* state;
extern HMODULE module;
bool enabled();
void* patch_slot(void** slot,void* replacement);
void* saved_slot(void** slot);
template<class T> T original(void* object,unsigned index) {
    return reinterpret_cast<T>(saved_slot(*reinterpret_cast<void***>(object)+index));
}
template<class T> bool patch_method(void* object,unsigned index,T callback) {
    return patch_slot(*reinterpret_cast<void***>(object)+index,reinterpret_cast<void*>(callback))!=nullptr;
}
struct Pixels { unsigned width=0,height=0; std::vector<unsigned char> bgra; };
std::shared_ptr<const Pixels> image(unsigned width,unsigned height);
bool install_gdi();
LONG install_gpu();
}
