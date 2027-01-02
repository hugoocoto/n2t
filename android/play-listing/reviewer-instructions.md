# Google Play App access instructions

n2t is an Android client for persistent terminal and graphical workspaces. The app opens to the Hosts screen and does not require an n2t account.

## Review with the offline demo

1. Launch n2t and tap **Try offline demo** on the Hosts screen. A network connection, camera permission, credentials and a remote server are unnecessary.
2. Start in **Terminal**. Open the keyboard, type `help`, and press Enter to see the sample commands. Try `ls` or `echo hello`.
3. Tap **Hide keyboard**, then **Controls → Overview**. Tap **Graphics**. Try the on-screen color choices, then touch and drag the sample shape. Try pinch-to-zoom.
4. Open **Controls → Overview** or **Controls → More → Tabs** to switch back to Terminal. Use **Disconnect** or Android Back to return to Hosts. **Privacy policy** is available from Hosts and opens in the browser.

## Functionality that requires a real host

QR pairing, adding a host, SSH authentication, direct TCP and Iroh connectivity, listing or attaching to live standalone sessions, and starting or controlling real remote programs require a compatible n2t host that the device can reach. The offline demo provides interactive sample sessions and workspace navigation.

For a live review, use an authorized, reachable n2t host. Open **Scan QR** or **Add host → Paste URI** and use that host's pairing information. Verify the pinned host fingerprint when shown. Open the saved host to enter its workspace. Use the host card menu to open **Standalone sessions** when applicable. [n2t connection and host setup guide](https://github.com/hugoocoto/n2t/blob/main/docs/guide.md#ssh-pairing-and-iroh)
