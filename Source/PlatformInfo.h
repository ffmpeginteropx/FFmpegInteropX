#pragma once

#include "pch.h"

class PlatformInfo
{
private:
    static std::mutex guard;
    static bool hasCheckedXbox;
    static bool isXbox;

public:
    static bool IsXbox()
    {
        if (!hasCheckedXbox)
        {
            std::lock_guard lock(guard);
            if (!hasCheckedXbox)
            {
                try
                {
                    isXbox = winrt::Windows::System::Profile::AnalyticsInfo::VersionInfo().DeviceFamily() == L"Windows.Xbox";
                }
                catch (...)
                {
                }
                hasCheckedXbox = true;
            }
        }
        return isXbox;
    }
};
