# Host regression tests

Configure the firmware once with `cmake --preset Release` to fetch its dependencies.
Use a separate native build for these tests.

```sh
cmake -S test/host -B build/host
cmake --build build/host -j
ctest --test-dir build/host --output-on-failure
```

Pass `-Ddeps="$PWD/build/Debug/_deps"` to the host configure command to use a Debug dependency cache.
The tests run production code with a simulated clock, transport and service endpoints.
They do not model hardware timing or thread scheduling.
