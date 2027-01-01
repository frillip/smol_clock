#pragma once
#include "Arduino.h"
struct FakeWiFi
{
    String macAddress() const
    {
        return String("EC:64:C9:06:D4:D0");
    }
};
extern FakeWiFi WiFi;
