#include "ble_security.hpp"

#include <cstring>

namespace
{
bool equals(const char* command, const char* text)
{
    return std::strcmp(command, text) == 0;
}

bool starts_with(const char* command, const char* prefix)
{
    return std::strncmp(command, prefix, std::strlen(prefix)) == 0;
}
}

bool ble_command_is_read_only(const char* command)
{
    if (command == nullptr || command[0] == '\0') return true;

    /* STATS:... reads, except the two that erase. */
    if (starts_with(command, "STATS:"))
    {
        return !equals(command, "STATS:RESET") && !equals(command, "STATS:HISTORY_CLEAR");
    }

    static const char* const READ_ONLY[] = {
        "GET_TIME",
        "MAC:GET",
        "DEVICE:GET",
        "DEVICE:NAME:GET",
        "OTA:STATUS",
        "OTA:INFO",
        "WIFI:STATUS",
        "AUDIO:UPLOAD_STATUS",
        "AUDIO:GET_DEVICE_ID",
        "AUDIO:LIST_TRACKS",
        "AUDIO:LIST_TRACKS_ALL",
        "BOTTLE:STATUS",
        "POMO:LAP_STATUS",
        "ERRORS:GET",
        "MODULES:GET",
        "LOG:GET",
        "LOG:NEXT",
        "VOLUME:NIGHT:GET",
    };
    for (const char* entry : READ_ONLY)
    {
        if (equals(command, entry)) return true;
    }
    /* Paged track list: AUDIO:LIST_TRACKS_ALL:<page> */
    return starts_with(command, "AUDIO:LIST_TRACKS_ALL:");
}
