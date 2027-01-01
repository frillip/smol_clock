// What src/net/updater.cpp needs of the Arduino core, on the host.
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>

// strlcpy, as the ESP's newlib has it: glibc only from 2.38 (Ubuntu 24.04);
// older ones (Ubuntu 22.04, a common WSL) lack it.
#if defined(__GLIBC__) && (__GLIBC__ < 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ < 38))
static inline size_t strlcpy(char *destination, const char *source, size_t size)
{
    size_t length = strlen(source);

    if (size != 0)
    {
        size_t copied = length < size - 1 ? length : size - 1;

        memcpy(destination, source, copied);
        destination[copied] = '\0';
    }
    return length;
}
#endif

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
    void print(const char *text)
    {
        out += text;
    }
    void print(char c)
    {
        out += c;
    }
};

class HardwareSerial : public Stream
{
};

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
    size_t length() const
    {
        return text.size();
    }
    bool startsWith(const char *start) const
    {
        return text.compare(0, strlen(start), start) == 0;
    }
    friend String operator+(const String &a, const String &b)
    {
        return String((a.text + b.text).c_str());
    }
};

class IPAddress
{
  public:
    String toString() const
    {
        return String("192.0.2.1");
    }
};

extern uint32_t fake_millis;
static inline uint32_t millis(void)
{
    return fake_millis;
}
static inline void delay(unsigned long ms)
{
    fake_millis += (uint32_t)ms;
}

struct EspClass
{
    int restarts = 0;
    void restart()
    {
        restarts++;
    }
};
extern EspClass ESP;
