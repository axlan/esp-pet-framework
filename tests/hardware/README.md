# Checks that need a board

The emulator has no radio, so nothing here has an automated test. Use
`examples/idf_basic`, and follow along with `idf.py monitor`.

Passed on an ESP32, with a PC's WiFi card as the router and as the phone: 1, 4 for
45 seconds and 3 minutes with the device powered, 5, 7 and 9 (under 1%). With
ESP-IDF 6.1.1: 4 for 20 seconds, and setup. With the WiFi code before that: stopping
the broker from 6, a gateway that goes silent, and updates that crash, which roll
back. `espet setup --port`, also with a wrong password and right after a factory
reset, and 10 restarts under constant serial input. `espet setup` without
`--port`, with a real NetworkManager, on a freshly erased device: it found the
device, set up WiFi and MQTT, and the device appeared in Home Assistant by itself.
3 from an Android phone, where the page opened by itself, then MQTT setup from a PC
with `espet config set`. 3 has not been run from an iPhone.

Passed on an ESP32-S3 over its built-in USB port, with ESP-IDF 5.5.7 and the UART
as the main console: 10, with every `espet` command that works over a cable, a
crash into safe mode and back, a factory reset, and `espet setup --port` with a
network that does not exist, which reports the failure. WiFi has not been used on
this chip, and nothing has been run on a C3.

1. **Retry while setup is open.** Set the device up, switch the router off, and
   wait for the setup network (3 minutes). Switch the router on. The device must
   reconnect within about a minute and close the setup network.
2. Erase the flash, then `espet setup` with and without `--port`. The device must be online in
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
10. Serial commands over the built-in USB port of an ESP32-S3 or C3. Then restart
    10 times with `reboot`, while a program sends `info` again as soon as each
    reply arrives. The app must start every time, and `espet info` must show no
    crashes afterwards. A board that came with other firmware may need BOOT held
    while RESET is pressed before the first flash, and RESET once more after it.
11. **Strongest access point.** With two access points of the same name, the device
    must join the nearer one. Then set it up again from a phone, which must stay on
    the setup network meanwhile. Not run yet.
12. **Time of an update.** Install a build, a second one, and then a third that differs
    little from the first, and compare the time until "Uploaded". On an ESP32 with a
    good signal: 8.7 s for the whole image of 987 KB, 6.3 s for 496 KB of changed
    sectors, 1.4 s for 16 KB. Bad WiFi makes the difference larger: 38 to 133 s for
    a whole image, 2 to 12 s for 16 KB.
