#pragma once
#include <filesystem>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/rex_app.h>
#include <rex/runtime.h>
#include <rex/system/gpu_plugin.h>

class FacebreakerApp : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;
  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<FacebreakerApp>(new FacebreakerApp(ctx, "facebreaker", PPCImageConfig));
  }
 protected:
  void OnPreSetup(rex::RuntimeConfig& config) override {
    config.graphics = rex::system::LoadGpuPlugin("xenos", "metal");
  }
  void OnPostSetup() override {
    if (runtime() && runtime()->file_system()) {
      auto device = std::make_unique<rex::filesystem::HostPathDevice>(
          "\\Device\\FacebreakerCache", std::filesystem::absolute("assets"), false);
      if (device->Initialize()) {
        runtime()->file_system()->RegisterDevice(std::move(device));
        runtime()->file_system()->RegisterSymbolicLink("cache:", "\\Device\\FacebreakerCache");
      }
    }
  }
};
