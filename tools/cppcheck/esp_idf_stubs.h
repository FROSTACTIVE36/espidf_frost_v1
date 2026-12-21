/*
 * Stand-ins for ESP-IDF macros, used only by tools/cppcheck/run_cppcheck.sh.
 *
 * cppcheck runs without the ESP-IDF include paths, so it cannot see these
 * macros and misreads the code around them (false nullPointer and
 * unsignedLessThanZero reports). Each stand-in matches the real definition.
 * This file is never compiled into the firmware.
 */
#pragma once

/* components/json/cJSON/cJSON.h */
#define cJSON_ArrayForEach(element, array) \
    for (element = (array != NULL) ? (array)->child : NULL; element != NULL; element = element->next)
