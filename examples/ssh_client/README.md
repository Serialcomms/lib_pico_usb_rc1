# ssh_client

Connects to an SSH server on the host and prints a command's output, or
with `-DSSH_SHELL=ON` opens a shell. The console is UART1.

Needs the SDK's mbedTLS submodule, fetched once:

```sh
git -C $PICO_SDK_PATH submodule update --init lib/mbedtls
```

```sh
cmake -B build -DPICO_BOARD=pico2   # or pico, ...
cmake --build build
```

The device is 192.168.137.2; give the host's NCM adapter 192.168.137.1/24
by hand (no DHCP).

USB ID `1209:000A`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#7-ssh_client).
