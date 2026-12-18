# hid_joystick

A 4-axis, 16-button joystick that drives itself: the stick traces a
circle and the buttons press in turn.

```sh
cmake -B build -DPICO_BOARD=pico2   # or pico, ...
cmake --build build
```

USB ID `1209:0002`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#2-hid_joystick).
