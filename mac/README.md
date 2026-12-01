# Mac helpers

| Script | What |
|---|---|
| `zm2-wifi-setup` | Sends Wi-Fi name and password to the player over the USB link (typed locally, never stored on the Mac) |
| `zm2-spotify-setup` | Stores your Soloist API key on the player (root-only file) |
| `zm2-backup` | Copies the whole card system to the Mac over SSH: `ZM2_HOST=<player-ip> ./zm2-backup` (expects your key at `./zm2_ssh_key`). The backup contains your Wi-Fi, Spotify and Roon credentials: keep it private |
