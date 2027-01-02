# Google Play App access instructions

n2t is an Android client for persistent terminal and graphical workspaces. The app opens to the Hosts screen and does not require an n2t account. Tap **Privacy policy** on Hosts to open it in the browser.

## Review with a live host

The developer must authorize reviewers to use a dedicated n2t host reachable from the review device. Obtain the pairing details and any required credentials separately through **Play Console → App access**.

1. On Hosts, tap **Scan QR** to scan the host's pairing code or **Add host → Paste URI** to paste its pairing URI.
2. Verify the pinned host fingerprint when shown.
3. Follow the path for your pairing type.
   - **SSH** — Open the saved host to enter its workspace. Use **Disconnect** to return to Hosts. If available, open **Standalone sessions** from the host card menu.
   - **TCP** — Pairing opens **Standalone sessions** directly.

[n2t connection and host setup guide](https://github.com/hugoocoto/n2t/blob/main/docs/guide.md#ssh-pairing-and-iroh)
