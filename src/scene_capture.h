#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace oratan::scene_capture {
void Configure(std::filesystem::path folder, std::function<void(std::string)> notify);
void Request();
void OnPresent(uint8_t* base);
void Shutdown();
}  // namespace oratan::scene_capture
