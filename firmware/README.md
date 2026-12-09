# ESP-NOW remote (board rc v0.2): basic firmware and a receiver example

Two ESP-IDF projects that talk to each other over ESP-NOW with the protocol in `rc_proto.h`:

| Folder | What |
|---|---|
| `remote/` | firmware for the remote board (ESP32-C3, five buttons, 128 x 32 OLED) |
| `receiver-example/` | the receiving side on any ESP32 board: pairing, checking and answering commands |

State: both BUILD but NEITHER HAS BEEN RUN ON HARDWARE in this form. They were cut down from the full firmware, whose pairing,
open / stop / close and display have been tried on one remote against one controller. Sleep and wake on battery have not been
tested in either version.

## What it does
- Up, stop, down send OPEN, STOP, CLOSE to the selected receiver. Left and right choose the receiver; with two or more paired
  there is also ALL. The display shows the receiver's name and its answer.
- Pairing: hold left and right until the display shows PAIR while the receiver has its pairing window open. During pairing,
  down removes the selected receiver and stop leaves.
- On battery the remote sleeps after `awake_s` and wakes on up, down, left or right; that press is then carried out. The stop
  button cannot wake it (IO10 is not a wake-up pin of the ESP32-C3).
- Settings over USB: `show`, `set <name> <value>`, `forget all`.

Left out on purpose: searching radio channels, polling the position while something moves. Remote and receivers therefore share
one fixed radio channel (remote: setting `channel`; receiver: `RADIO_CHANNEL`). A receiver that is joined to Wi-Fi sits on its
access point's channel, so the remote must be set to that channel.

## Protocol in short
- Pairing: X25519 key agreement; both sides keep a 16-byte key. The key never goes over the air.
- Every command and answer carries an 8-byte HMAC-SHA256 tag over the packet and both addresses.
- Every command carries a counter that only goes up; the receiver ignores older ones (replay) and answers a repeat without
  carrying it out again.
- Pairing is only possible while the receiver's window is open. Anyone in radio range can pair during that time.

## Receiver example
`receiver-example/main/main.c` moves a pretend curtain and prints a line per command. Put your own code into `do_open`,
`do_stop`, `do_close` and `is_moving`. The pairing window opens for 60 s after power-up and when the button on `PAIR_PIN` is pressed.

## Build
ESP-IDF v5.3:

    cd remote            && idf.py set-target esp32c3 && idf.py build
    cd receiver-example  && idf.py set-target esp32s3 && idf.py build     (or any other ESP32 target; check PAIR_PIN)

## Remote board pins
IO0 up, IO1 down, IO3 left, IO4 right, IO10 stop, IO6 / IO7 I2C (display 0x3C, battery gauge MAX17048 0x36), IO8 display
supply (low = on), IO20 USB sense. `flip` = 1 turns the picture for board rc v0.2, where the display sits rotated.
