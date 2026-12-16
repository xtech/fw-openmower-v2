# Host test: the sound state machine

`src/drivers/sound/sound_state_machine.*` is pure logic (no hardware, no service), so it can
be walked through on the host. These scenarios are the specification of the announcements:
they are much cheaper than a mower and catch the "why did it not beep?" questions.

It is a target of the host test project (see [../README.md](../README.md)):

```sh
cmake -S test/host -B build/host
cmake --build build/host --target sound_state_machine -j
ctest --test-dir build/host -R sound_state_machine --output-on-failure
```

`stub/SoundServiceBase.hpp` holds only the `SoundId` enum: the real header derives from
`ServiceExt` and pulls ChibiOS in, which the host cannot compile. `gen_stub.py` generates it
from `services/sound_service.json` and the result is checked in - rerun
`python3 gen_stub.py` from this directory after changing that enum.
`stub/drivers/gps/gps_driver.h` is checked in for the same reason: the sound types only need
the RTK enum, while the real GPS header includes `ch.h`/`hal.h`.
