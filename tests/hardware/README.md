# Checks that need a board

The emulator has no radio, so nothing here has an automated test. Use
`examples/idf_basic`, and follow along with `idf.py monitor`.

Passed on an ESP32, with a PC's WiFi card as the router and as the phone: 1, 4 for
45 seconds and 3 minutes with the device powered, 5, 7 and 9 (under 1%). With
ESP-IDF 6.1.1: 4 for 20 seconds, and setup. With the WiFi code before that: stopping
the broker from 6, a gateway that goes silent, and updates that crash, which roll
back. `espet setup` has only been run against a stand-in for `nmcli`.

1. **Retry while setup is open.** Set the device up, switch the router off, and
   wait for the setup network (3 minutes). Switch the router on. The device must
   reconnect within about a minute and close the setup network.
2. Erase the flash, then `espet setup`. The device must be online in
   MQTT and Home Assistant with no manual step.
3. Set up from an Android phone and from an iPhone. The page should open by itself.
4. Router off for 1 minute, then for 10. Repeat, and also cut the device's power
   while the router is off.
5. Change the network name for good. Recover through the setup network.
6. Block only the internet, then stop the broker. Expect no restart and no setup network.
7. With a phone on the setup page, check that retries do not disconnect it.
8. Hang a task in a busy loop with interrupts off. The watchdog must restart the
   device. The emulator runs with watchdogs disabled.
9. `espet info --tasks` when idle. The target is under 1% of one core for
   `esp_pet`, `httpd` and `mqtt_task` together.
