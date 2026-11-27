# cores3-eth-test

- Use `~/.platformio/penv/bin/pio` (6.1.19); `/usr/local/bin/pio` is an older duplicate (6.1.18).
- `platform = espressif32@6.5.0` is pinned: an unversioned platform resolves to a globally installed Tasmota fork without the `m5stack-cores3` board.
- Board serial/upload port: `/dev/cu.usbmodem14101` (ESP32-S3 native USB, 303A:1001). Upload works without download mode.
- Build: `pio run -e node1` (envs node1..node4; plain `pio run` builds all four); flash: `pio run -e node1 -t upload`; monitor: `pio device monitor`.
- NODE_ID (1..4, from `-DNODE_ID=n`) selects the board's podium: it derives the MAC last byte, static IP, and OSC address `/crt/<id>/touch`.
- `nodeN_cap` envs build the CAP1203 (Qwiic I2C slider) variant on Port A (`-DTOUCH_CAP1203`); default `nodeN` builds use the AT42QT1011 GPIO sensor.
- Network: Mac en5 (AX88179 USB Ethernet) = 192.168.50.1/24 via a switch, no DHCP server. Board falls back to static 192.168.50.200+NODE_ID (.201-.204).
- Test: `nc -ul 9000` (receive alive packets); `echo hi | nc -u -w1 192.168.50.201 9001` (send to board 1; .202-.204 for the others); `echo "rel 2000" | nc -u -w1 192.168.50.201 9001` (set release hold ms); `echo "sens 16" | nc -u -w1 192.168.50.201 9001` (set CAP1203 sensitivity, 1–32 in 1x steps, `_cap` builds only).
