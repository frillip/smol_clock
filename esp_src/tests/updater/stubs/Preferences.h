// NVS as a map of "partition/key" to bytes, the default partition "nvs".
#pragma once
#include <map>
#include <stddef.h>
#include <string.h>
#include <string>
#include <vector>

extern std::map<std::string, std::vector<unsigned char>> fake_nvs;
extern int nvs_writes;

class Preferences
{
    std::string prefix;
    bool read_only = true;

  public:
    bool begin(const char *, bool only_read, const char *partition = NULL)
    {
        prefix = std::string(partition != NULL ? partition : "nvs") + "/";
        read_only = only_read;
        return true;
    }
    void end(void)
    {
    }
    bool isKey(const char *key)
    {
        return fake_nvs.count(prefix + key) != 0;
    }
    bool remove(const char *key)
    {
        return !read_only && fake_nvs.erase(prefix + key) != 0;
    }
    size_t getBytesLength(const char *key)
    {
        return isKey(key) ? fake_nvs[prefix + key].size() : 0;
    }
    size_t getBytes(const char *key, void *data, size_t size)
    {
        if (getBytesLength(key) == 0 || getBytesLength(key) > size)
        {
            return 0;
        }
        memcpy(data, fake_nvs[prefix + key].data(), getBytesLength(key));
        return getBytesLength(key);
    }
    unsigned char getUChar(const char *key, unsigned char none)
    {
        return isKey(key) ? fake_nvs[prefix + key][0] : none;
    }
    size_t putBytes(const char *key, const void *data, size_t size)
    {
        if (read_only)
        {
            return 0;
        }
        nvs_writes++;
        fake_nvs[prefix + key].assign((const unsigned char *)data,
                                      (const unsigned char *)data + size);
        return size;
    }
};
