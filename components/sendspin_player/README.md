# sendspin_player

Sendspin player for the bridge: a Sendspin server (Music Assistant) connects
over Wi-Fi, the decoded PCM goes into the `audio_pipe` that `bt_source`
streams to the speaker. C++ glue around
the sendspin-cpp library behind the C façade
`include/sendspin_player.h`, which carries the contract: threads, audio
accounting, delay knobs, availability, pairing, restarts and memory.

## Dependencies

From the component registry (`idf_component.yml`):

- `sendspin/sendspin-cpp` 0.10.0, exact: the glue depends on the library's
  threading and accounting rules, which change between minor versions. It
  pulls in `bblanchon/arduinojson`, `esphome/noise-c`, `esphome/libsodium`,
  `esphome/micro-flac` and `espressif/esp_websocket_client`.
- `espressif/mdns` ~1.15.1.

The library's roles are chosen in sdkconfig (`CONFIG_SENDSPIN_ENABLE_*`):
player and controller on, everything else off. Its threads run on the core
`CONFIG_PTHREAD_TASK_CORE_DEFAULT` selects (unpinned in this project, see
the header).

`CMakeLists.txt` relaxes one warning in the library build
(`missing-field-initializers`): the library initialises an ESP-IDF struct
that has gained a member it does not name; the omitted member is zero, which
keeps the previous behaviour.

## Use

```c
sendspin_player_config_t sc = SENDSPIN_PLAYER_CONFIG_DEFAULT();
sc.pipe = pipe;            /* the pipe given to bt_source_set_pipe() */
sc.pipe_ms = ring_ms;      /* its depth */
ESP_ERROR_CHECK(sendspin_player_start(&sc));
/* and in the bt_source event callback: */
sendspin_player_bt_event(evt);
```

Requires `cfg_init()`, the default event loop, `wifi_start_sta()` and
`bt_source_init()` first.

## Console

```
bridge> sendspin token
OK token=SP:...
bridge> sendspin
OK sendspin=paired sync=yes stream=no audio=speaker avail=yes records=1 guest_access=off vol=50 delay=200 buffer=1000000
bridge> sendspin guest on
OK sendspin_guest=on
bridge> sendspin unpair confirm
OK pairings erased, rebooting
```

`sendspin restart` rebuilds the client (as a settings change of transport,
name or buffer size does).

## Storage

NVS namespace `sendspin`: `keypair` (client identity), `rec_<n>` and
`rec_order` (pairing records), `pairing_psk` (behind the pairing token),
`last_played`. The output delay is the bridge's `delay` setting in
`bridge_cfg`, shared with the console. A settings factory reset leaves the
`sendspin` namespace alone; `sendspin unpair confirm` erases all of it except
`keypair`.
