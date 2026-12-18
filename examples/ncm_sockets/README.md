# ncm_sockets

Services written with Berkeley sockets (`<sys/socket.h>`, `<poll.h>`,
blocking calls) on lib_pico_ipv4's POSIX layer.

```sh
cmake -B build -DPICO_BOARD=pico2   # or pico, ...
cmake --build build
```

Set up the host first: [HOST_SETUP.md](../../docs/HOST_SETUP.md).

USB ID `1209:0008`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#11-ncm_sockets).
