# ssh_server

A USB network adapter with an SSH console and nothing else: DHCP from
the host, mDNS for the name.

Needs the SDK's mbedTLS submodule, fetched once:

```sh
git -C $PICO_SDK_PATH submodule update --init lib/mbedtls
```

```sh
cmake -B build -DPICO_BOARD=pico2 -DSSH_PASSWORD=...   # or pico, ...
cmake --build build
```

Set up the host first: [HOST_SETUP.md](../../docs/HOST_SETUP.md).

USB ID `1209:000B`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#8-ssh_server).
