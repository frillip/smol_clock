// What src/assist/assist.cpp needs of the Arduino core, on the host.
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>

class Stream
{
  public:
    std::string out;
    virtual ~Stream()
    {
    }
    size_t printf(const char *format, ...) __attribute__((format(printf, 2, 3)))
    {
        char text[1024];
        va_list arguments;
        va_start(arguments, format);
        int length = vsnprintf(text, sizeof(text), format, arguments);
        va_end(arguments);
        out += text;
        return (size_t)length;
    }
};

// Only named in the network headers' types.
class IPAddress
{
};

extern uint32_t fake_millis;
static inline uint32_t millis(void)
{
    return fake_millis;
}
static inline uint32_t esp_random(void)
{
    return 0x1000U;
}
struct EspClass
{
    uint32_t free_heap = 150000;
    uint32_t getFreeHeap()
    {
        return free_heap;
    }
};
extern EspClass ESP;

class String
{
    std::string text;

  public:
    String(const char *value = "") : text(value)
    {
    }
    const char *c_str() const
    {
        return text.c_str();
    }
};
class HardwareSerial : public Stream
{
};
