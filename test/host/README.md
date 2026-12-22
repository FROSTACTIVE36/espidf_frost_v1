# Host unit tests (NFR-QA-01)

Unity tests for the reminder engine, Pomodoro, the configuration JSON parser
and the bottle-away prompt (FR-HYD-15). They build the firmware sources in `main/` unchanged with the PC
compiler; `stubs/` stands in for ESP-IDF (log, timer, NVS) and for the
display, audio and statistics modules. No board or ESP-IDF install needed.

```
cmake -S test/host -B build-host-tests -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang
cmake --build build-host-tests
ctest --test-dir build-host-tests --output-on-failure
```

- CMake downloads Unity and cJSON from GitHub on the first configure.
- Use clang (or GCC 14+). GCC 13 rejects `sadhana_config = {}` in
  `reminder_engine.cpp` because of a compiler bug.
- Time is fake: `fake::set_wall_time()` and `fake::advance_ms()` in
  `stubs/test_support.hpp` drive both `time()` and `esp_timer_get_time()`.
- Set `FROST_TEST_VERBOSE=1` to see the firmware's ESP_LOG output.
- CI (`.github/workflows/ci.yml`) runs these and the esp32s3 firmware build on every push.
