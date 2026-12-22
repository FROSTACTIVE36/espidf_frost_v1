# FROST Aura firmware security

This page covers how firmware updates are protected (NFR-SEC-02) and what to
do before production. Decisions by Raj, 22 Dec 2026:

- Signed app images, with the private key kept on Raj's PC and never in git.
- Secure boot and flash encryption are documented here for production only.
  No eFuses are burned on development boards.

## 1. Signed updates (NFR-SEC-02)

A release build signs the app image with an RSA-3072 key (Secure Boot V2
signature format). A board running a signed release checks the signature of
every new image before it switches to it, both over Wi-Fi OTA and the app
upload. An image signed with another key, or not signed at all, is refused
with `Image failed verification` and error E27. The board keeps running the
current firmware.

This uses `CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT`, so nothing is burned
into eFuses. The public key is taken from the signature block of the running
image. That means the first signed image has to be flashed once over USB.

### Create the key (once, on the release PC)

```
python -m espsecure generate-signing-key --version 2 --scheme rsa3072 secure/frost_signing_key.pem
```

- `secure/*.pem` and every `*.pem` file are ignored by git.
- Keep an offline backup, such as an encrypted USB stick in a safe place. If
  the key is lost, boards running signed firmware can only be updated again
  over USB.
- Never copy the key into CI, a cloud machine, chat or e-mail.

### Build a signed release

```
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.signed" fullclean build
```

`sdkconfig.signed` turns on signed images and points the build at
`secure/frost_signing_key.pem`. The build stops if the key is missing. The
output `build/frost_espidf_v1.bin` is signed. The `-unsigned.bin` next to it
is not for release.

Remove `sdkconfig` before switching between a normal build and a signed
build, because the defaults only fill settings that are not set yet.

### First flash and later updates

1. Flash the signed build over USB once (`idf.py -p COMx flash`). This also
   writes the bootloader that does the rollback (FR-OTA-03).
2. After that, update over OTA or through the app as usual, always with
   images signed by the same key.

Normal development builds (`sdkconfig.defaults` only) stay unsigned. CI builds
them that way, so CI never needs the key.

## 2. Production hardening (documented only, not done)

These steps burn eFuses. They cannot be undone, and a mistake can make a board
unusable. Do them only on production units, after a dry run on one spare
board, and only with Raj's go-ahead.

### Secure Boot V2

- Turn on `CONFIG_SECURE_BOOT` and `CONFIG_SECURE_BOOT_V2_ENABLED` with the
  same RSA-3072 key. Then the ROM also checks the bootloader, not only the app.
- On first boot the bootloader burns the key digest into eFuse and enables
  secure boot. From then on, only images signed with this key will run.
- Consider revoking unused key slots and disabling ROM download mode
  (`CONFIG_SECURE_UART_ROM_DL_MODE` or `CONFIG_SECURE_DISABLE_ROM_DL_MODE`)
  after factory test.

### Flash encryption

- Turn on `CONFIG_SECURE_FLASH_ENC_ENABLED` in Release mode. Development mode
  lets the encryption be switched off later and is not secure.
- NVS then needs NVS encryption (`CONFIG_NVS_ENCRYPTION`) with an
  `nvs_keys` partition, which changes `partitions.csv`.
- The SPIFFS partition holding audio and animation assets is encrypted as
  well, so plan the factory flashing flow for it.

### Order on the line

1. Flash the factory image over USB with secure boot and flash encryption
   turned on in the build.
2. First boot burns the eFuses and encrypts flash. This takes a while; do not
   remove power.
3. Run the end-of-line test (`FROST EOL ...`).
4. Write the per-device factory NVS (NFR-SEC-03 developer key) before
   encryption, or as an encrypted NVS image.

## 3. Bluetooth (NFR-SEC-01)

Covered in `main/bluetooth.cpp`: Just Works bonding with LE Secure
Connections. Commands that change settings are accepted only over an
encrypted link.

## 4. Developer service key (NFR-SEC-03)

The key for the developer service bypass (`DEV:ERRORS:OFF:<key>`) is no
longer in the source or in the build environment. Each board gets its own key
over the USB cable, at the factory or on the bench:

```
FROST FACTORY DEVKEY SET <16..64 letters or digits>
FROST FACTORY DEVKEY STATUS      -> FROST_DEVKEY: set | none
FROST FACTORY DEVKEY CLEAR
```

- Only a salted SHA-256 of the key (with the board's MAC) is stored, in NVS
  namespace `frost_fact`. The key cannot be read back.
- A board without a key answers `ERROR:DEV_DISABLED` to every developer
  command. Five wrong keys lock the command until the next reboot.
- Keep the per-board keys in the factory records, not in git.
- Erasing all of NVS also erases the key; set it again over USB.
