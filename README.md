# tc-onedrive -- Total Commander file system plugin for OneDrive

A WFX plugin that shows your OneDrive (personal or Microsoft 365 / work account)
in Total Commander's Network Neighborhood as a regular directory with a full set
of operations: browse, download, upload, create/delete folders, delete, rename
and move.

## Features

- OneDrive tree browsing via Microsoft Graph API v1.0
- Download of any file (progress shown by Total Commander)
- Upload: simple `PUT /content` up to 4 MiB, resumable upload in 5 MiB chunks
  (`createUploadSession`) for larger files
- Create folders, delete files and folders, rename and move
- Background transfers (BG_DOWNLOAD / BG_UPLOAD)
- OAuth 2.0 Device Code Flow (RFC 8628): tenant `common` supports both personal
  Microsoft accounts and work/school accounts (requires your own app
  registration, see below)
- Tokens on disk are protected with DPAPI (bound to the Windows user) and stored
  in a file with a current-user-only ACL; if the ACL cannot be verified, tokens
  are kept in memory only
- 32- and 64-bit builds as one pair of files: `onedrive.wfx` (32-bit) and
  `onedrive.wfx64` (64-bit) -- this is how Total Commander distinguishes plugin
  bitness (see the
  [WFX SDK 64-bit support note](https://ghisler.github.io/WFX-SDK/64_bit_support.htm))

## Install

Prebuilt binaries: [GitHub Releases](https://github.com/dkubatov/tc-onedrive/releases)
(`onedrive_wfx.zip`: `onedrive.wfx` + `onedrive.wfx64` + `config.ini.example`).
To build from source, see [Build](#build).

1. Unpack the archive into a permanent directory: `onedrive.wfx` (32-bit) and
   `onedrive.wfx64` (64-bit) must sit **side by side with the same base name** --
   TC picks the right one automatically for 32- and 64-bit versions.
2. Total Commander -> Configuration -> **File system plugins (FS)** -> **Add** ->
   select `onedrive.wfx` (64-bit TC will use `onedrive.wfx64` itself).
3. Open Network Neighborhood -> **OneDrive**. On first access the
   **connection wizard** opens -- a single window with three steps.

## Connect

The connection wizard (single window, three steps):

- **Step 1.** Button **"Open registration portal..."** (one-time, about 5
  minutes, in the Microsoft portal in a browser). An alternate link
  (*entra.microsoft.com*) is available if the main portal is not reachable.
- **Step 2.** Paste the **Application (client) ID** into the field, select the
  account type (common / personal only / organization only), optionally set a
  local mirror folder -> **"Connect"**.
- **Step 3.** A device code appears in the same window: click **"Open sign-in
  page"**, enter the code in the browser, sign in. The window closes itself with
  **"Done"**. On failure you can press **"Retry"** or **"Cancel"**.

After that the ClientId is stored in `config.ini` and no repeated sign-in is
needed (refresh token). To switch accounts: TC -> **Disconnect** (`FsDisconnect`)
drops the stored tokens, the next access starts the wizard again.

## App registration

There is no public client_id suitable for a third-party application (device code
flow + `Files.ReadWrite.All`): first-party Microsoft applications do not allow
user consent for such scopes. You need your own registration (free, ~5 minutes):

1. Open <https://aka.ms/msalappregistration> -> **New registration**.
2. Name: `TC OneDrive`. **Supported account types** -- the important part:
   - *"Accounts in any organizational directory and personal Microsoft accounts"* --
     **recommended**: one application works for both personal and work OneDrive;
   - *"Personal Microsoft accounts only"* -- personal OneDrive only (the plugin
     switches itself to the `consumers` endpoint);
   - *"My organization only"* (single tenant) -- one work tenant (`organizations`
     endpoint; you can put the tenant id into `Tenant`).

   Redirect URI: leave empty -> **Register**. For personal OneDrive the app is
   still registered in an organization directory -- create a free one on the
   portal via **"Create a tenant"**.
3. Copy the **Application (client) ID** -- this is your `ClientId`.
4. **Authentication** -> **Add a platform** -> *Mobile and desktop
   applications* -> tick `https://login.microsoftonline.com/common/oauth2/nativeclient`
   -> **Add**. Then, on the same page, scroll down and **set
   "Allow public client flows" to "Yes"** -> **Save**. This is **required**:
   without it sign-in fails with `AADSTS70002` -- the most common error, and the
   switch is easy to miss.
5. **API permissions** -> **Add a permission** -> Microsoft Graph -> *Delegated* ->
   add `Files.ReadWrite.All` and `User.Read` (`offline_access` is already there)
   -> **Add**. For a work tenant without user consent, an administrator clicks
   **Grant admin consent**.

The wizard performs these steps with you; this section is for manual setup.

## Configuration

File `%APPDATA%\TCOneDrive\config.ini` (created automatically), section
`[onedrive]`:

| Key            | Default    | Description                                                        |
|----------------|------------|--------------------------------------------------------------------|
| `ClientId`     | *(empty)*  | set by the wizard; can be entered manually                         |
| `Tenant`       | `common`   | `common`, `consumers`, `organizations` or a tenant id; the wizard selects the value based on the account type chosen at registration |
| `DriveId`      | *(empty)*  | id of a specific drive (empty = default drive)                     |
| `ChunkSize`    | `5242880`  | upload session chunk size, bytes                                   |
| `LogLevel`     | `1`        | 0 off, 1 errors, 2 info, 3 debug (written to `plugin.log`)          |
| `NoMessageBox` | `0`        | `1` = device-code sign-in without a dialog (headless; the code is written to `plugin.log`) |
| `MirrorDir`    | *(empty)*  | local mirror folder; a copy of every file downloaded from OneDrive is saved here under its relative path (subfolders are created automatically, e.g. `C:\Users\me\OneDriveMirror\Docs\a.txt`). Empty = disabled. Mirror errors are logged to `plugin.log` and never abort the download. |

Example:

```ini
[onedrive]
ClientId=xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx
MirrorDir=C:\Users\me\OneDriveMirror
```

## Stored data and security

Tokens are stored in `%APPDATA%\TCOneDrive\tokens.dat`, encrypted with
current-user DPAPI and protected by a restricted ACL (current user only). The
plugin sends tokens nowhere except `login.microsoftonline.com` and
`graph.microsoft.com`; no other network endpoints are contacted.

## Troubleshooting

- `AADSTS70002` / `AADSTS7000218` ("must be marked as 'mobile'") -- "Allow
  public client flows" is not set to Yes, or the *Mobile and desktop
  applications* platform is missing. See [App registration](#app-registration),
  step 4.
- `AADSTS9002346` -- the account does not match the endpoint: check the
  Supported account types of your registration; for personal accounts the
  plugin switches to `consumers` automatically.
- `AADSTS700016` (unauthorized_client) -- wrong `ClientId`, or the app does not
  support tenant `common`.
- `AADSTS65001` (consent) -- permissions not consented: the user confirms during
  sign-in, or an administrator grants admin consent; for personal accounts make
  sure `Files.ReadWrite.All` is present in API permissions.
- *"This plugin is 32-bit only, but you are using a 64-bit version of Total
  Commander"* for a 64-bit build -- the file is named `*.wfx` instead of
  `*.wfx64`. TC determines bitness by extension: rename `x.wfx` to `x.wfx64`
  (and keep `x.wfx` next to it).
- Plugin log: `%APPDATA%\TCOneDrive\plugin.log` (see `LogLevel`).

## Build

See [skills/onedrive-wfx-build/SKILL.md](skills/onedrive-wfx-build/SKILL.md):
Linux cross-compilation with mingw-w64 (`./build.sh`, both x86_64 and i686; a
rootless toolchain unpacked from .deb packages is also described), or native
MinGW / MSVC on Windows.

## Testing

Release gate -- `tests/run_all.sh` (exit code 0 = release allowed):

- build both architectures with 0 warnings (`-Wall`);
- exported symbols of `onedrive.wfx` / `onedrive.wfx64` exactly match
  `src/onedrive.def`;
- unit tests (`tests/test_unit.c`): 141 passed, 0 failed;
- plugin API harness (`tests/harness.c`): 16 passed, 0 failed, for both x64 and
  x86.

On Linux the harness binaries run under Wine (rootless, unpacked from .deb).
See [skills/onedrive-wfx-build/SKILL.md](skills/onedrive-wfx-build/SKILL.md)
and [skills/onedrive-wfx-install-test/SKILL.md](skills/onedrive-wfx-install-test/SKILL.md).

## Repository layout

```
inc/fsplugin.h                    official WFX SDK header (ghisler/WFX-SDK)
inc/fsplugin_h_guard_*.h          WIN32_FIND_DATA -> A for ANSI prototypes under -DUNICODE
src/od.h                          internal module contract (util/auth/graph/main)
src/onedrive.def                  export list (single source of truth)
src/main.c                        WFX entry points, path mapping
src/setup.c                       connection wizard (Win32 dialog, device-code UI)
src/auth.c                        OAuth2 device code flow, token storage
src/graph.c                       Microsoft Graph HTTP client
src/util.c                        utf8<->utf16, ini, path->item cache
src/json.c, src/json.h            cJSON (vendored, MIT)
build.sh, Makefile                cross build x64/x86
tests/                            run_all.sh, unit tests, plugin harness
skills/                           build / install-test instructions
AGENTS.md                         project context for AI agents
```

## License

MIT -- see [LICENSE](LICENSE).
