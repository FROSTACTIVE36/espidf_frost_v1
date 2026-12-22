# Firmware signing key (NFR-SEC-02)

This folder holds `frost_signing_key.pem` on the release PC only.
It is ignored by git (`.gitignore`) and must never be committed, mailed or
uploaded. Keep an offline backup: if the key is lost, boards running signed
firmware can only be updated again over USB.

See `docs/SECURITY.md` for how to create the key and build signed firmware.
