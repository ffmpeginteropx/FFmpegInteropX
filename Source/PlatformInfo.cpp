#include "pch.h"
#include "PlatformInfo.h"

std::mutex PlatformInfo::guard;
bool PlatformInfo::hasCheckedXbox = false;
bool PlatformInfo::isXbox = false;
