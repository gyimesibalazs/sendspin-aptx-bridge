# config

Settings, serial console and Wi-Fi station for the bridge. The contracts
are in the headers:

- `include/cfg_settings.h`: settings in NVS (namespace `bridge_cfg`),
  cached in RAM, change listeners, text interface for the console. Board
  dependent defaults (the PCM ring depth, the sampling rate and the sample
  width) follow `cfg_port_has_psram()`.
- `include/cfg_values.h`: parsing and formatting of values (Bluetooth
  address, codec and transport names, on/off, ranges, names); no ESP-IDF
  dependency.
- `include/cfg_console.h`: the serial console, extension points for other
  components (commands, status fields), the OK/ERR answer convention.
- `include/cfg_wifi.h`: station bring-up, reconnect, power save, link state.

C symbols use the `cfg_` prefix (settings, console) and `wifi_` (station);
the plain `config_` prefix is avoided because the Bluetooth controller
library exports many `config_*` symbols.

## Start-up order

```c
nvs_flash_init();                 /* main; erase and retry on NO_FREE_PAGES / NEW_VERSION_FOUND */
esp_event_loop_create_default();  /* main */
cfg_init();                       /* load settings */
/* other components: cfg_on_change(), cfg_console_register(), cfg_status_register(),
   wifi_register_state_cb() may be called from here on */
wifi_start_sta();                 /* esp_netif_init, STA netif, esp_wifi_init/start */
cfg_console_start();              /* REPL on the stdio console (UART0) */
```

Bluetooth may be brought up before or after `wifi_start_sta()`.

## Console example

```
bridge> wifi "My Network" "pass phrase 123"
OK wifi_ssid="My Network" wifi_password=<set> (connecting)
bridge> speaker JBL Charge 5
OK speaker_addr=<none> speaker_name="JBL Charge 5"
bridge> get delay
OK delay=200
bridge> set ring 5
ERR ring must be an integer 50..2000 (ms)
```

## Host tests

`test/host/config` builds `cfg_values.c` and `cfg_settings.c` with an
in-memory replacement for `cfg_port_esp.c`.
