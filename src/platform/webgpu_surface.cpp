#include "platform/webgpu_context.h"
#include "platform/window_backend.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#if defined(__APPLE__)
#define GLFW_EXPOSE_NATIVE_COCOA
#import <QuartzCore/CAMetalLayer.h>
#elif defined(_WIN32)
#define GLFW_EXPOSE_NATIVE_WIN32
#else
// GLFW may have been compiled with just one of the two Linux backends.
// Native accessors only need the opaque display/window types.
#define GLFW_NATIVE_INCLUDE_NONE
#define GLFW_EXPOSE_NATIVE_X11
#define GLFW_EXPOSE_NATIVE_WAYLAND
using Display = struct _XDisplay;
using Window = unsigned long;
using RRCrtc = unsigned long;
using RROutput = unsigned long;
#endif
#include <GLFW/glfw3native.h>

#if defined(__linux__)
#pragma weak glfwGetX11Display
#pragma weak glfwGetX11Window
#pragma weak glfwGetWaylandDisplay
#pragma weak glfwGetWaylandWindow
#endif

WGPUSurface CreateWebGPUWindowSurface(WGPUInstance instance, NativeWindowHandle handle)
{
  auto* window = static_cast<GLFWwindow*>(handle.handle);
  WGPUSurfaceDescriptor desc{};
#if defined(__APPLE__)
  NSWindow* cocoaWindow = glfwGetCocoaWindow(window);
  NSView* view = cocoaWindow.contentView;
  view.wantsLayer = YES;
  CAMetalLayer* layer = [CAMetalLayer layer];
  layer.contentsScale = view.window.backingScaleFactor;
  view.layer = layer;
  WGPUSurfaceDescriptorFromMetalLayer native{};
  native.chain.sType = WGPUSType_SurfaceDescriptorFromMetalLayer;
  native.layer = (__bridge void*)layer;
#elif defined(_WIN32)
  WGPUSurfaceDescriptorFromWindowsHWND native{};
  native.chain.sType = WGPUSType_SurfaceDescriptorFromWindowsHWND;
  native.hwnd = glfwGetWin32Window(window);
  native.hinstance = GetModuleHandle(nullptr);
#else
  WGPUSurfaceDescriptorFromWaylandSurface wayland{};
  if (glfwGetWaylandDisplay && glfwGetWaylandWindow
#ifdef GLFW_PLATFORM_WAYLAND
      && glfwGetPlatform() == GLFW_PLATFORM_WAYLAND
#endif
      && (wayland.display = glfwGetWaylandDisplay())) {
    wayland.chain.sType = WGPUSType_SurfaceDescriptorFromWaylandSurface;
    wayland.surface = glfwGetWaylandWindow(window);
    desc.nextInChain = &wayland.chain;
    return wgpuInstanceCreateSurface(instance, &desc);
  }
  if (!glfwGetX11Display || !glfwGetX11Window) return nullptr;
  WGPUSurfaceDescriptorFromXlibWindow native{};
  native.chain.sType = WGPUSType_SurfaceDescriptorFromXlibWindow;
  native.display = glfwGetX11Display();
  if (!native.display) return nullptr;
  native.window = glfwGetX11Window(window);
#endif
  desc.nextInChain = &native.chain;
  return wgpuInstanceCreateSurface(instance, &desc);
}
