#if defined(__APPLE__) && defined(__GNUC__) && !defined(__clang__)
// The SDK umbrella header uses Clang Blocks. Supply the native GLFW types.
#include <cstdint>
#include <objc/objc.h>
using CGDirectDisplayID = std::uint32_t;
#define GLFW_NATIVE_INCLUDE_NONE
#endif

#include <imgui_impl_glfw.cpp>
