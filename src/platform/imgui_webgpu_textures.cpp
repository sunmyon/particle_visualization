// ImGui's bundled WGPU backend caches user texture bind groups by view ID
// without exposing a removal API. Keep the extension in the same translation
// unit so a resized projection preview can retire its previous view.
#include <imgui_impl_wgpu.cpp>
#include "platform/webgpu_context.h"

void ForgetWebGPUImGuiTexture(WGPUTextureView view)
{
  if (!view) return;
  auto* backend = ImGui_ImplWGPU_GetBackendData();
  if (!backend) return;
  const auto id = reinterpret_cast<ImTextureID>(view);
  const ImGuiID key = ImHashData(&id, sizeof(id));
  auto& entries = backend->renderResources.ImageBindGroups.Data;
  for (auto it = entries.begin(); it != entries.end(); ++it) {
    if (it->key == key) {
      wgpuBindGroupRelease(static_cast<WGPUBindGroup>(it->val_p));
      entries.erase(it);
      break;
    }
  }
}
