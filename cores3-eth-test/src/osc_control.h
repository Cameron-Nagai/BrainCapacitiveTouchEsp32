#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>

struct OscControl {
    enum Action { Sensitivity, ReleaseHold, Recalibrate } action;
    int32_t value;
};

static bool oscString(const uint8_t *data, size_t size, size_t &pos, const char *&text)
{
    if (pos >= size) return false;
    size_t start = pos;
    text = (const char *)(data + start);
    while (pos < size && data[pos] != 0) pos++;
    if (pos == size) return false;
    size_t end = (pos + 4) & ~(size_t)3;
    if (end > size) return false;
    for (; pos < end; pos++) if (data[pos] != 0) return false;
    return true;
}

static bool parseOscControl(const uint8_t *data, size_t size, int node, OscControl &out)
{
    size_t pos = 0;
    const char *address, *types;
    if (!oscString(data, size, pos, address) || !oscString(data, size, pos, types))
        return false;
    char prefix[24];
    snprintf(prefix, sizeof(prefix), "/crt/%d/", node);
    const char *command;
    if (strncmp(address, prefix, strlen(prefix)) == 0) command = address + strlen(prefix);
    else if (strncmp(address, "/crt/all/", 9) == 0) command = address + 9;
    else return false;
    if (strcmp(command, "recalibrate") == 0) {
        if (strcmp(types, ",") != 0 || pos != size) return false;
        out = {OscControl::Recalibrate, 0};
        return true;
    }
    if (strcmp(types, ",i") != 0 || size - pos != 4) return false;
    uint32_t bits = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos + 1] << 16) |
                    ((uint32_t)data[pos + 2] << 8) | data[pos + 3];
    int32_t value;
    memcpy(&value, &bits, sizeof(value));
    if (strcmp(command, "sensitivity") == 0 && value >= 1 && value <= 32)
        out = {OscControl::Sensitivity, value};
    else if (strcmp(command, "release_hold") == 0 && value >= 0 && value <= 5000)
        out = {OscControl::ReleaseHold, value};
    else return false;
    return true;
}
