# ncm_iperf

An iPerf 2 endpoint on lib_pico_ipv4's TCP: a listener on port 5001 and
a keypress that runs a test towards the host.

```sh
cmake -B build -DPICO_BOARD=pico2   # or pico, ...
cmake --build build
```

Set up the host first: [HOST_SETUP.md](../../docs/HOST_SETUP.md).

USB ID `1209:0006`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#6-ncm_iperf).
