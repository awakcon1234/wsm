# Remote access: the Mac in a browser, and MCP over HTTP

`wsm remote` is a small web server on the Windows PC. It gives:

- **People** a full macOS desktop in any modern browser (another PC, a tablet, a phone), with
  keyboard and mouse, clipboard sync, file transfer and stream settings.
- **AI agents** the same tools as [`wsm mcp`](MCP.md) over MCP's Streamable HTTP transport at
  `/mcp`, so an agent on another machine can see and drive the Mac.

## Turning it on

From the WSM window: **Remote access** → **Start**. You can choose *This PC only* or *Your
network*, change the port, copy the sign-in link, and turn on **Start with WSM**.

From a terminal:

```powershell
wsm remote                 # http://127.0.0.1:17430/  (this PC only)
wsm remote --lan           # also from other devices on your network
wsm remote --port 18000
```

| Option | Effect |
| --- | --- |
| `--lan` | Listen on all network interfaces (`--bind 0.0.0.0`) |
| `--bind ADDR` | Listen on this IPv4 address (default `127.0.0.1`) |
| `--port N` | Port (default 17430; 17421 and 17422 are WSM's own) |
| `--token T` | Use this access token for this run instead of the saved one |
| `--web DIR` | Serve the page from another folder (development) |
| `--no-tls` | Serve `http://` only (no certificate is made or used) |

The server prints its addresses with the token attached (`https://…/#token=…` and
`http://…/#token=…`). Open one of those links once: the page exchanges the token for a cookie and
removes it from the address bar.

## HTTPS

The same port serves both `http://` and `https://`: the server looks at the first byte a client
sends (a TLS handshake starts with `0x16`, an HTTP request with a letter). Old `http://` links keep
working. TLS is Windows' own (SChannel): TLS 1.3, or 1.2 where Windows has no 1.3.

Use `https://` from other devices. It is encrypted, and browsers only give a page their
low-latency video decoder (WebCodecs) on a secure page: `https://`, or `http://` on the PC itself
(`127.0.0.1`, `localhost`). On `http://` from another device the page falls back to buffered
playback (MSE, about 40–70 ms later) and shows a tip with a link to the `https://` address and to
the certificate.

**The certificate.** On first start the server makes its own certificate authority, *WSM Remote CA
(&lt;PC name&gt;)*, and a server certificate signed by it, for `localhost`, `127.0.0.1`, the PC's
name, `<name>.local` and every network address of the PC in a private range (10/8, 172.16/12,
192.168/16, and 100.64/10 as used by Tailscale). The CA is limited to those names and ranges
(X.509 name constraints), so trusting it on a device doesn't let it vouch for any other website.
An address outside those ranges gets no `https://` certificate (use `http://` or a VPN there).
Devices trust the `https://` addresses once they install the CA:

- **Download**: `http://<PC address>:17430/wsm-ca.crt` (no token needed: it is public). Also
  `/wsm-ca.pem`, and `/wsm-ca.mobileconfig` for iPhone, iPad and Mac. The WSM window has
  **Download certificate** and **Copy link** under *Remote access → Connect*.
- **Windows**: open `wsm-ca.crt` → **Install Certificate** → *Current User* → *Place all
  certificates in the following store* → **Trusted Root Certification Authorities**. Chrome, Edge
  and Firefox use it (restart the browser).
- **macOS**: open `wsm-ca.crt` (or the `.mobileconfig`), add it to the *login* keychain, then in
  **Keychain Access** open it → *Trust* → *When using this certificate*: **Always Trust**.
- **iPhone / iPad**: open `/wsm-ca.mobileconfig` in Safari → *Allow* → **Settings → Profile
  Downloaded → Install**. Then **Settings → General → About → Certificate Trust Settings** and turn
  on full trust for *WSM Remote CA*.
- **Android**: download `wsm-ca.crt`, then **Settings → Security (and privacy) → More security
  settings → Encryption & credentials → Install a certificate → CA certificate**. (Firefox for
  Android uses its own store: Settings → About Firefox, tap the logo five times, then turn on
  *Use third party CA certificates*.)
- **Agents and scripts**: `curl --cacert wsm-ca.pem https://…/mcp` (Windows' own curl also needs
  `--ssl-no-revoke`: the CA publishes no revocation list); Node: `NODE_EXTRA_CA_CERTS=wsm-ca.pem`.

**Where it lives.** `runtime\config\remote-ca.crt` and `remote-tls.crt` are the public
certificates. The private keys (ECDSA P-256) never leave the Windows user's key store (Microsoft
Software Key Storage Provider, not exportable), named `WSM Remote CA <id>` and `WSM Remote TLS
<id>` after the WSM folder. Nothing is added to a Windows certificate store. The server
certificate is valid for 397 days and is issued again by itself (same CA and key) 30 days before
it ends, or as soon as the PC's addresses change (a new Wi-Fi, a VPN coming up): the check runs
every few seconds. Devices that trust the CA need nothing new then. A new CA, which devices must
install again, is only made when its key or file is gone, the PC was renamed, or the WSM folder is
used by another Windows user or PC (the keys stay with the user profile). If certificates can't
be made, the server says why in `runtime\logs\remote.log` and serves `http://` only.

## Access token

Every request except the sign-in page needs the token: from the cookie the link sets, an
`Authorization: Bearer <token>` header, or `?token=`. The token is random (192 bits) and is kept
in `runtime\config\remote-token`. **Rotate token** in the WSM window, or deleting that file,
replaces it. Old links and old agent configurations then stop working.

Requests from other websites are refused (Origin check), and the cookie is `HttpOnly` and
`SameSite=Strict` (and `Secure` when signed in over `https://`).

**`http://` is not encrypted.** On *Your network*, anyone who can watch `http://` traffic can read
the token and the screen: use the `https://` links. Or keep the default (this PC only) and reach it
through an SSH tunnel or a VPN such as Tailscale or WireGuard:

```bash
ssh -L 17430:127.0.0.1:17430 you@windows-pc     # then open http://127.0.0.1:17430/ locally
```

## The page

- **Desktop**: the Mac's screen, as H.264 video from the GPU's encoder when the browser can decode
  it (WebCodecs on a secure page, else buffered MSE playback), otherwise as JPEG (or PNG when
  lossless) tiles of only what changed.
  **Fit** scales it to the window. In fullscreen, browsers that support keyboard lock (Chrome,
  Edge) pass keys such as Esc to the Mac too.
- **Keyboard**: all keys, as the physical key positions. **Ctrl→⌘** turns Ctrl shortcuts into
  ⌘ shortcuts for Windows keyboards. The **⌘ Keys** menu sends combinations the browser or Windows
  would otherwise catch (⌘Tab, ⌘Space, ⌘Q, Force Quit, screenshots…). **View only** ignores input.
- **Clipboard**: text copied on the Mac appears in the panel and in your clipboard. Pasting in
  the page sends your clipboard to the Mac first, so ⌘V pastes what you copied locally.
- **Files**: browse the Mac's home folder, download, upload (button or drag and drop onto the
  desktop: dropped files go to the Desktop, or to the open folder while Files is showing), new folder, open on the Mac, move to Trash.
- **Stream**: presets (Low bandwidth, Balanced, High, Max, Lossless), or quality, frame-rate limit
  (**Match macOS**, the default, follows the Mac's Displays > Refresh Rate: 60, 75, 90 or 120 Hz;
  or a fixed 10–120), scale (100/75/50 %) and lossless. The bar shows frames
  per second (as drawn by your browser) and bandwidth. The panel shows the whole path: frames
  **captured** from the Mac, **sent** by the PC, **received** and **shown** by the browser, the
  delay inside the PC (screen update arriving → frame sent), the encode time, and how often the
  picture had to be restarted. The Mac shows no more frames than its refresh rate, so that is all
  there is to capture: a fixed rate above it repeats frames while the picture moves (it tests the
  encoder, the network and your browser, and costs bandwidth and CPU for nothing else).
- **Redraw screen** starts the picture again: a new decoder in the browser and a full frame from
  the PC. The page does the same by itself when frames keep arriving but none was shown for a
  second (counted as a stall under **recovery**).
- **Agent**: how to connect an MCP client, and a console for listing and calling tools.
- **Jobs**: the background jobs agents started with the MCP `job` tool (also `xcode`,
  `simulator` and `logs` with `background=true`): state, command, directory, start and end, exit
  code, and the output streamed while it is written (colors kept, progress lines redrawn in place).
  **Stop** sends SIGTERM (then SIGKILL after 5 s); **Remove** and **Clear finished** delete jobs
  and their output from the Mac. A dot on the tab means a job is running. Watching doesn't keep
  the Mac awake; while it is asleep the last known list shows.
- **Info**: runtime state, start / sleep / shut down, and a switch for the Mac's Dock.

The runtime stays awake while someone is watching. If it is asleep or stopped, start it from **Info**.

## Agents (MCP over HTTP)

Endpoint: `http://<host>:17430/mcp`, or `https://<host>:17430/mcp` once the client trusts the
certificate ([HTTPS](#https)), with header `Authorization: Bearer <token>`.

**Claude Code**

```bash
claude mcp add --transport http wsm http://127.0.0.1:17430/mcp --header "Authorization: Bearer <token>"
```

**Clients with JSON settings**

```json
{
  "mcpServers": {
    "wsm": {
      "type": "http",
      "url": "http://127.0.0.1:17430/mcp",
      "headers": { "Authorization": "Bearer <token>" }
    }
  }
}
```

The tools and their behaviour are those of [`wsm mcp`](MCP.md#tools), including screenshots
and mouse/keyboard control. Replies are plain JSON (no server-sent events); `GET /mcp` returns 405
and `DELETE /mcp` ends nothing, since the server keeps no per-session state.

**Uploading files.** An agent can send a file to the Mac with the same token. The file appears
only once it is complete: it is written as `<name>.wsm-part.<pid>` and then renamed. Folders on
the way are created.

```bash
curl -T build.zip -H "Authorization: Bearer <token>" \
  "https://<host>:17430/api/files?path=~/uploads/build.zip&sha256=<hex>&mode=644"
# {"ok":true,"path":"/Users/wsm/uploads/build.zip","size":1234,"sha256":"…"}
```

`sha256` and `mode` are optional. If the content doesn't match `sha256`, the answer is 422 and
nothing is kept; if `path` is a folder, it is 409. The body needs a `Content-Length` (`curl -T`
and `--data-binary @file` send one). `GET /api/files/download?path=` fetches a file back. To have
the Mac fetch a URL itself, use the MCP `file_ops` tool with `action=download`.

## For WSM itself

`wsmd` starts and stops the server for the WSM window (`/api/remote/status`, `start`, `stop`,
`token`, `token/rotate`, `autostart`). The server writes `runtime\config\remote-state.json`
(process, address, viewers, `urls`, and `tls` + `https_urls` when HTTPS is on) every few seconds;
`/api/remote/status` passes them on as `url` / `lan_urls` and `tls` / `https_url` /
`https_lan_urls`; **Start with WSM** is the file
`runtime\config\remote-autostart` (`<bind> <port>`). Its console output goes to
`runtime\logs\remote.log`. Quitting WSM from the tray stops it.

The Jobs tab and the WSM window's **Agent jobs** view use `wsmd`'s `GET /api/mcp/jobs`,
`GET /api/mcp/jobs/output?id=&offset=&max=` (offset `-1`: the last `max` bytes),
`POST /api/mcp/jobs/stop` `{id, signal?}` and `POST /api/mcp/jobs/remove` `{id | "finished"}`;
the remote server forwards them. `wsmd` reads macOS over its persistent ssh session, without
waking the runtime or keeping it awake (`include/wsm/mcp_jobs.hpp`). Both pages share
`src/wsm-remote/jobs.js` (the WSM window loads it as `/ui/jobs.js`).
