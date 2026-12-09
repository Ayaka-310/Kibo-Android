#pragma once
#include <cstdint>
namespace kibo { namespace driver {
bool InstallPresentIntercept();
bool PresentWrapped();
uint64_t PresentFrames();
} }
