# Metadesk MCPB staging manifest

This is the manifest template, not a redistributable bundle. The
`--mcp-computer` argument in `manifest.json` is the **Item 2 opt-in
placeholder**. Replace it with the shipped flag before packaging.
The local profile also requires the Item 3 consent and stop controls.

Make one staging directory per supported OS/architecture. Copy the manifest
into it and narrow `compatibility.platforms` to the staged OS. Place the
target's executable at `server/metadesk-host` (preserve its execute bit) or
`server/metadesk-host.exe` on Windows, with its required production runtime
libraries, notices and platform signing. Set the Windows staging manifest's
`entry_point` to the `.exe` path. Use the existing release packagers as the
source for the runtime dependencies. Do not include authentication material
or a pre-armed desktop profile.

With the [MCPB CLI](https://github.com/modelcontextprotocol/mcpb/blob/main/CLI.md)
installed, run these from the staging directory:

```sh
mcpb validate manifest.json
mcpb pack
```

Before distributing, install the resulting bundle in a compatible harness on
the target platform; check discovery, local consent and stop in an isolated test
desktop. The manifest only declares local stdio. Remote configurations use the
[NIP-98 proxy setup](../../docs/computer-use.md#remote-host).
