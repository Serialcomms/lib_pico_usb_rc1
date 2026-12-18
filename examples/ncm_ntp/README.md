# ncm_ntp

Takes a DHCP lease from the host, resolves an NTP server through the
lease's DNS server and sets the always-on timer from SNTP.

```sh
cmake -B build -DPICO_BOARD=pico2   # or pico, ...
cmake --build build
```

Set up the host first: [HOST_SETUP.md](../../docs/HOST_SETUP.md).

USB ID `1209:0007`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#4-ncm_ntp).
