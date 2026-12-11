# Credits and third-party notices

This project is MIT for its own code, except where noted. Third-party tools used
during development are listed here; those with restrictive licenses are **not**
redistributed and their code is not copied into this repository.

## Graphics backend

- **PCSX2 / GSdx** (https://github.com/PCSX2/pcsx2) — GPL-3.0. The optional
  hardware backend is a separate GPL-3.0 process built from PCSX2 sources; see
  `patches/pcsx2-gsdx-backend.patch` and `evidencias/ETAPA_R49/PLANO_GS_HARDWARE.md`.
  The recomp runtime itself stays MIT.
- **plutovg** (https://github.com/sammycage/plutovg) — MIT, and **plutosvg**
  (https://github.com/sammycage/plutosvg) — MIT, and **rapidyaml/ryml**
  (https://github.com/biojppm/rapidyaml) — MIT. Build-time dependencies of the
  GPL-3.0 PCSX2 backend; fetched by `scripts/build_gsdx_deps.sh` and not
  redistributed or linked into the MIT runtime.

## Animation / asset research (external tools, not redistributed)

- **cvm_tool** — CRI ROFS/CVM decryptor by *roxfan*, modified by *JayFoxRox*
  (https://github.com/JayFoxRox/cvm_tool). roxfan's contributions have no
  explicit license (all rights reserved); JayFoxRox's are CC0. It was used as an
  external command-line tool to inspect the user's own disc image. No cvm_tool
  code or binary is included in this repository.
- **Blender CCS Importer** by *Al-Hydra*
  (https://github.com/Al-Hydra/blender_ccs_importer). Its license limits use to
  members of a specific Discord and to CC2 titles, so it was used **only as
  documentation/reference** while reverse-engineering the CCS container. No code
  from it was copied; the runtime implementation is independent, based on
  observing the file structures. The tool itself is not redistributed.
- **7-Zip** (https://www.7-zip.org) — LGPL-2.1+ (with the unRAR restriction);
  used only as an external tool to unpack the ISO.
- **NumPy** (https://numpy.org) — BSD-3-Clause; used in local analysis scripts
  under `scripts/`/`work`, not linked into the runtime.

## Other references

- VLC tables adapted from **Play!** (BSD 2-clause, notice in
  `runtime/src/ipu/NOTICE`).
- **ps2sdk** headers and **wgpu-native/Dawn** as noted in `README.md`.

## Game data

No game code, models, textures, audio or animation data is redistributed.
Decrypted containers and extracted assets used during development live under
`work/` and are ignored by git. Use your own disc image.
