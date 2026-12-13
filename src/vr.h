#pragma once

#include <cstdint>

namespace oratan::vr {
#ifdef ORATAN_OPENXR
void Configure();
void Shutdown();
void Recenter();
bool BeginBattle(float target_depth);
void SelectEye(int eye);
void EndBattle();
int32_t SwapTag();
bool Requested();
#else
inline void Configure() {}
inline void Shutdown() {}
inline void Recenter() {}
inline bool BeginBattle(float) {
  return false;
}
inline void SelectEye(int) {}
inline void EndBattle() {}
inline int32_t SwapTag() {
  return -1;
}
inline bool Requested() {
  return false;
}
#endif
}  // namespace oratan::vr
