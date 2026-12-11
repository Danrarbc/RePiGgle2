# etcpak (vendored subset)

The ETC2 RGBA encoder from [etcpak](https://github.com/wolfpld/etcpak), commit
`3d716e1550023dc5ff8b602636af8b76584e0b66`, unmodified. BSD-3-Clause; see `LICENSE.txt`.

RePiGgle2 uses `CompressEtc2Rgba` to transcode the game's DXT5 textures for GPUs
without BC support (the Raspberry Pi's V3D). Only the files that function needs are here.
