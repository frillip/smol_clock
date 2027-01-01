// The OTA slot: begun, written, ended or aborted, in that order.
#pragma once
#include <stddef.h>
#include <stdint.h>
struct FakeUpdate
{
    bool begun = false;
    int begins = 0, aborts = 0;
    size_t size = 0, got = 0;
    bool begin(size_t bytes)
    {
        if (begun)
        {
            return false; // the one before was never ended
        }
        begun = true;
        begins++;
        size = bytes;
        got = 0;
        return true;
    }
    size_t write(uint8_t *, size_t length)
    {
        got += length;
        return length;
    }
    bool end()
    {
        bool whole = begun && got == size;

        begun = false;
        return whole;
    }
    void abort()
    {
        begun = false;
        aborts++;
    }
};
extern FakeUpdate Update;
