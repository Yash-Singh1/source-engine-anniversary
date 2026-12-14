#pragma once
#include "x86bridge_pe.h"

#include <initializer_list>
#include <string>
#include <string_view>

namespace pe {
template<class T> T *guest(x86b_gptr address) {
    return static_cast<T *>(x86b_host(address));
}
template<class T> T &at(x86b_gptr address, size_t offset) {
    return *guest<T>(address + offset);
}

void log(const std::string &message);
std::u16string widen(std::string_view text);
// "Z:\..." for a host path: Wine maps Z: to the host root.
std::string windowsPath(std::string_view path);
x86b_value call(x86b_gptr fn, x86b_conv conv, x86b_ret result, std::initializer_list<uint32_t> words,
                x86b_gptr self = 0);
x86b_gptr heapAlloc(size_t size, bool clear = false);
bool heapFree(x86b_gptr pointer);
} // namespace pe
