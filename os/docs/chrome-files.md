# Google Chrome: where the files come from

This is the list of outside files behind the [Google Chrome](chrome.md) package: where each one comes from, how it is checked, and the versions and
hashes that were current when the package was made. It is for developers who update the package or want to check it. None of these files are in the
repository.

## Google's signing key

`dv-chrome` trusts Chrome because Google signs its Debian repository. The key is **Google's Linux package signing key**, published at
`https://dl.google.com/linux/linux_signing_key.pub`.

- Primary key fingerprint: `EB4C 1BFD 4F04 2F6D DDCC EC91 7721 F63B D38B 4796`. Google states this fingerprint on `https://www.google.com/linuxrepositories/`.
- The trust rests on HTTPS to Google's two hosts, the same as for anyone who follows Google's instructions for apt.
- The key file was imported into a keyring of its own with `gpg --import`, which checks the subkeys' binding signatures. Its fingerprint matched Google's
  page.

[`tools/chrome/mkkeys.py`](../tools/chrome/mkkeys.py) writes [`user/chrome/cr_keys.h`](../user/chrome/cr_keys.h) from the key file: the primary key and
the signing subkeys that had not expired. The copy it was made from was 19,640 bytes, SHA-256
`54dea5f6c2a26091578cf52a999cebc6b64df478d37ad4dce96376b711e3b27c`. It holds these signing subkeys (the same three `gpg --list-keys` shows as valid):

| Subkey fingerprint | Expires |
|---|---|
| `0F06FF86BEEAF4E71866EE5232EE5355A6BC6E42` | 2027-01-29 |
| `0E225917414670F4442C250DFD533C07C264648F` | 2028-01-07 |
| `B8DBE9CCAF2116F84A084BD61D09C015006FEAB8` | 2029-03-09 |

**When Google adds a new signing subkey** (it has done so every year), run `mkkeys.py` on the new key file and ship `dv-chrome` again before the old subkey
expires. Until then `dv-chrome` refuses Google's list, and the installed Chrome stays as it is.

The checker is [`user/chrome/cr_pgp.c`](../user/chrome/cr_pgp.c): an OpenPGP version 4 signature over a binary document, RSA, SHA-256/384/512, with the
key's and the signature's dates checked. The same checker serves the Signal package with Signal's key ([signal.md](signal.md)).

## Google's repository

`https://dl.google.com/linux/chrome/deb/`, as apt uses it:

| File | Checked by |
|---|---|
| `dists/stable/Release` | `Release.gpg` (armoured), made with one of the subkeys above, RSA, SHA-256 |
| `dists/stable/main/binary-amd64/Packages` | its size and SHA-256 in the signed Release |
| `pool/main/g/google-chrome-stable/google-chrome-stable_VERSION-1_amd64.deb` | its size and SHA-256 in Packages |

These files change with every Chrome release, so no hash of them is fixed in the code. An example from the time the package was made:

| | |
|---|---|
| version | `google-chrome-stable` 159.0.8154.112-1 |
| `.deb` | 151,773,312 bytes, SHA-256 `41145cd1d7b45a1e6138cb5dd57af3ceadd500693c011638c9befc8be8cede84` |
| unpacked | 460 MB |

Only `data.tar.xz` is used. The package's install scripts are never run.

What Chrome links to (`readelf -d` of `chrome`, `chrome_crashpad_handler` and its own libraries) and what it opens later (NSS's modules, libpulse, GTK 3)
are all in `lib-debian`, the set first made for Discord ([discord-files.md](discord-files.md)). Chrome needed no extra library.

**The processor:** Google asks for a 64-bit processor with SSE3. The program agrees: AVX and AVX2 code is only reached behind run-time checks. Nothing in
`dv-chrome` uses more than plain x86-64.

## Fonts, GTK's schemas and keyboard data (`/usr/lib/dv-debian`)

These are part of `lib-debian` and are shared by Chrome, Discord and Signal. The starters point GTK and fontconfig at them through
[`user/include/debdata.h`](../user/include/debdata.h): `FONTCONFIG_FILE`, `GSETTINGS_SCHEMA_DIR` and `XKB_CONFIG_ROOT`.

**Fonts and GTK's schemas** come from Debian 13 (trixie), `deb.debian.org`, checked the same way as the libraries in [discord-files.md](discord-files.md):
`dists/stable/InRelease` with Debian's archive and release keys, then `main/binary-amd64/Packages.xz` by the SHA-256 in InRelease, then each package by
the SHA-256 in Packages. The packages are read as data; nothing in them runs. GTK's schemas were compiled with `glib-compile-schemas --strict` (GLib's own
file format, the same in every version).

| Debian package | Version | Bytes | SHA-256 |
|---|---|---|---|
| fonts-liberation | 1:2.1.5-3 | 1475396 | `3d5c47480067b9615f6bf9b0eda6eefcab9d837af609827015445e8e759b5b8c` |
| fonts-dejavu-core | 2.37-8 | 840460 | `86635b3d25b3655fc11cb3ecc3af59f0bf19643b02b94f2de48bd10253cdba12` |
| fonts-noto-color-emoji | 2.051-0+deb13u1 | 10110428 | `03141cd51c0e9ff8ad858fcf2d8234f8a00ae4d7a0872df43a71519359c54e8c` |
| libgtk-3-common | 3.24.49-3 | 4908188 | `9161bd6b9933384073ac5bacd6a3bb1e2998877a605411d73041fb0b7fadd605` |

The files on the disk:

| File | Bytes | SHA-256 |
|---|---|---|
| `/usr/lib/dv-debian/fonts/DejaVuSans-Bold.ttf` | 708920 | `a4c5bc453ca281d90ea079e596da7ae0dfeb5777497c29ec254e76d97ff6f890` |
| `/usr/lib/dv-debian/fonts/DejaVuSans.ttf` | 759720 | `57f73e11f51999432bf7ab22ce55b6f945d5eca1bf824404cfa9ec2e3718c84e` |
| `/usr/lib/dv-debian/fonts/DejaVuSerif-Bold.ttf` | 356668 | `aac3f559445d23f0f567a243f91f3f6ad6cb4b5cafa1521a3479fffe0637f0bd` |
| `/usr/lib/dv-debian/fonts/DejaVuSerif.ttf` | 380660 | `8cb29f7db250ebb2551a6ce2c1e0bfd5a0eb520e9e233370db0493e82e1f36f7` |
| `/usr/lib/dv-debian/fonts/LiberationMono-Bold.ttf` | 308068 | `ddce09ee3483b2d5faf61f0baba8592e76e0ac6dd4ab36683e5334c288bf5eef` |
| `/usr/lib/dv-debian/fonts/LiberationMono-BoldItalic.ttf` | 284184 | `2ec6f3e5bd9b24c7fb04c229a1ee64f600e4072c03a041c96c2d62974c2ede2c` |
| `/usr/lib/dv-debian/fonts/LiberationMono-Italic.ttf` | 281608 | `016743fc425a1b61eb349c72c02f3da6a1349d1da7a5d9aded27321397eed955` |
| `/usr/lib/dv-debian/fonts/LiberationMono-Regular.ttf` | 319624 | `5883330d94debd992952cd8f0571b225f478c2d797d3f36c7521b0a5c9bde0f2` |
| `/usr/lib/dv-debian/fonts/LiberationSans-Bold.ttf` | 414568 | `1b5f2da6f4cadce4c05b9ecebe3a6fcd374eb95ae443605e799f4c3287978939` |
| `/usr/lib/dv-debian/fonts/LiberationSans-BoldItalic.ttf` | 409108 | `352e9dc2be89f210dbd3c0fd5dfaf97135de70e0beb5f22378601861462493a7` |
| `/usr/lib/dv-debian/fonts/LiberationSans-Italic.ttf` | 415920 | `93ff5260834141b6f9d8f2b846d427f3a5dc492dbdce8ebdad406e38a38f34bb` |
| `/usr/lib/dv-debian/fonts/LiberationSans-Regular.ttf` | 410820 | `bade59d822652f76e6941aa87b40a87c13d1cc70db98ededb5011127efafd1d3` |
| `/usr/lib/dv-debian/fonts/LiberationSerif-Bold.ttf` | 370196 | `443a4dbd694b6e4689925947b456e0532e10b19c90fa32eb39ea6c2cd9db9ebd` |
| `/usr/lib/dv-debian/fonts/LiberationSerif-BoldItalic.ttf` | 376892 | `4b2635d2ec4d992373dcae577c742a98ecfd841ffc1b8a103b5f10db163dbc7a` |
| `/usr/lib/dv-debian/fonts/LiberationSerif-Italic.ttf` | 375760 | `de18fe26337e03241952dca46398d5b66f3c5738d080bfd284f66e67b926f597` |
| `/usr/lib/dv-debian/fonts/LiberationSerif-Regular.ttf` | 393692 | `9caef765d2e891c10dd73658894f01e660fe0c1c83e0bda7d6edf561d8f623d4` |
| `/usr/lib/dv-debian/fonts/NotoColorEmoji.ttf` | 11260748 | `dac5c27651082d6c53dab5081f50d2022ddf6877d730fa919cf6a4fc2af22de0` |
| `/usr/lib/dv-debian/schemas/gschemas.compiled` | 2349 | `1e621796723a48f5e78a16ccf078f3effb347df58eaf13d0686be121964fcb0f` |

`/usr/lib/dv-debian/fonts.conf` is DeviOS's own: [`data/usr/lib/dv-debian/fonts.conf`](../data/usr/lib/dv-debian/fonts.conf).

**Keyboard data** (`/usr/lib/dv-debian/xkb/`, 253 files, 2.3 MB) is Alpine's `xkeyboard-config` from Alpine v3.25, the same bytes as `alpine-base` has in
`/usr/share/X11/xkb/`, checked against Alpine's signed APKINDEX ([packages-alpine.md](packages-alpine.md)). It holds `rules/evdev`, `rules/base` and all of
`keycodes/`, `types/`, `compat/` and `symbols/` without their READMEs. It leaves out `geometry/` and the rules' `.xml` and `.lst` files, which libxkbcommon
never reads.

Each of these files is listed with its size and SHA-256 in [`pkg/alpine-files.txt`](../pkg/alpine-files.txt). Whoever publishes an update feed adds the
files themselves to it ([packages.md](packages.md)), and DeviOS's updater checks each one against the feed's signed list before it installs it
([update-contract.md](update-contract.md)).
