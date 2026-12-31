# Discord: where the files come from

This is the list of outside files behind the [Discord](discord.md) package and the `lib-debian` package it shares with Chrome and Signal: where each one
comes from, how it is checked, and the versions and hashes that were current when the package was made. It is for developers who update the packages or
want to check them. None of these files are in the repository.

## Discord's installer (fixed in the code)

`dv-discord` fetches one file of Discord's and refuses anything else: Discord's Linux package, which carries Discord's own launcher.

| | |
|---|---|
| file | `discord-1.0.176.deb`, version 1.0.176 |
| from | `https://stable.dl2.discordapp.net/apps/linux/1.0.176/discord-1.0.176.deb` |
| size | 4,646,178 bytes |
| SHA-256 | `732a5141ef8f2f05aeff5e9809c4ddfd6b4ca9b137bcb92369ac86247e6fce42` |

The version, size and hash are `DC_VER`, `DC_SIZE` and `DC_SHA` in [`user/discord/discord.h`](../user/discord/discord.h). Discord publishes no hash for
this file that we know of, so the trust rests on HTTPS to Discord's host (the server's ETag is its MD5). The package is read as data. Its install script
(`postinst`: it ends running Discords, deletes caches and reloads AppArmor) never runs. Four files are taken from `usr/share/discord/`: `discord` (the
launcher), `updater_bootstrap` (installs Discord into `~/.config/discord/app-VERSION`), `launcher.conf` and `discord.png`.

## Discord itself (fetched by Discord's installer)

Discord's installer reads the list at
`https://updates.discord.com/distributions/app/manifests/latest?channel=stable&platform=linux&arch=x64` and fetches the newest app and modules from
`stable.dl2.discordapp.net`, each checked against the `package_sha256` in that list. The files are brotli-compressed tar archives. These change with every
Discord release; an example, Discord stable 1.0.176 for Linux x64 (Electron 44.13.2, Chrome 152):

| File | Bytes | SHA-256 |
|---|---|---|
| app | 94228245 | `5cef7d682b6049add0754c74c246bd525d22d3808e893675317ef8c2c143fc23` |
| discord_desktop_core | 483756 | `ac5383bda08a130c325b06f719a0b4a333cb4a3e55b790eab283bcf6dce35ce1` |
| discord_erlpack | 1850974 | `b3fad285e4575e32360cbd84a3301adb19c4b8aa2a4f3f3f29a78f328cc4cc9a` |
| discord_spellcheck | 8976034 | `3fc3e3ce47549b694a06ea5378e74a1b33aa2b64df003ec17c08d578757aba7a` |
| discord_utils | 5177738 | `d2e56485a353caee969d9a0854cad56dd0c8df3e482da646da62313ff59c932b` |
| discord_voice | 37075184 | `e8c9a63879fd4a493a8d15e184eafd216d7aa1e1600bfd5ff04a27dbed4df43a` |

A first start installs whatever is newest that day, not necessarily this version.

## Debian 13 (trixie) for amd64: glibc and libraries (`lib-debian`)

Discord, Chrome and Signal are built for glibc, so DeviOS carries Debian's C library and the libraries they need in the package `lib-debian`: 114 files,
58.5 MB, in `/usr/lib/x86_64-linux-gnu`. [`/etc/devios/loaders`](../data/etc/devios/loaders) gives the programs in their folders Debian's loader
`ld-linux-x86-64.so.2` ([`kernel/addons/linux/elf.c`](../kernel/addons/linux/elf.c)); everything else on DeviOS keeps its own loader.

**How they were checked.** The files come from `deb.debian.org`. Debian's keys came from `https://ftp-master.debian.org/keys/` over HTTPS into a keyring of
their own, and each key's fingerprint is the one `https://ftp-master.debian.org/keys.html` states (that page says it is for information only: the trust
rests on HTTPS to Debian's site). `gpgv` on `dists/stable/InRelease` (Debian 13.8) found three good signatures:

| Key | Fingerprint of the key | Signed with (subkey) |
|---|---|---|
| Archive, 12/bookworm | `B8B80B5B623EAB6AD8775C45B7C5D7D6350947F8` | `4CB50190207B4758A3F73A796ED0E7B82643E131` |
| Archive, 13/trixie | `04B54C3CDCA79751B16BC6B5225629DF75B188BD` | `B8E5F13176D2A7A75220028078DBA3BC47EF2265` |
| Stable release, 13/trixie | `41587F7DB8C774BCCF131416762F67A0B2C39DE4` | the key itself |

Then `main/binary-amd64/Packages.xz` by the SHA-256 in InRelease (`be3d7d96a040eda0505c1808cccc67f183bbc05dff0842c50f88e6c396557412`), and each package by
the SHA-256 in Packages. No install script was run; only the libraries are used.

Each file of `lib-debian` is listed with its size and SHA-256 in [`pkg/alpine-files.txt`](../pkg/alpine-files.txt) (lines that end in `debian/lib-debian`).
Whoever publishes an update feed adds the files themselves to it ([packages.md](packages.md)), and DeviOS's updater checks each one against the feed's
signed list before it installs it ([update-contract.md](update-contract.md)). The fonts, GTK's schemas and keyboard data that `lib-debian` also carries are
listed in [chrome-files.md](chrome-files.md).

The Debian packages the libraries were taken from:

| Package | Version | Bytes | SHA-256 |
|---|---|---|---|
| libasound2t64 | 1.2.14-1+deb13u1 | 380896 | `5495496142d57e5ad6d581ac5456ec3c87f872c109a2bfb815d154b673eebc67` |
| libasyncns0 | 0.8-6+b5 | 12028 | `e7958777b0e3586349c57ac759a95b68f80d28e5bd1c4225705198b39b436115` |
| libatk-bridge2.0-0t64 | 2.56.2-1+deb13u2 | 68516 | `c0fe87ea1bdca2f938eaa8286af5ad38ecd15cf18c6cfb5961d7d46ac3192325` |
| libatk1.0-0t64 | 2.56.2-1+deb13u2 | 51996 | `24786bc90e3ff80c4d1d8bdb5ec18bb5f06df9081a5233eb080f3202fcf6a1c3` |
| libatomic1 | 14.2.0-19 | 9308 | `212b399aae2f7299203d261a57e49372e09565a9a5ea971905f94a3960366c05` |
| libatspi2.0-0t64 | 2.56.2-1+deb13u2 | 81056 | `65e9c9ecbd820fba2d04104cddd0bad33d256cbdfe0d1cb5365f10e363df2315` |
| libavahi-client3 | 0.8-16 | 48384 | `27df3f1c0190d13ec6d014c5515c2ec8e9a49d0983f48fc9e5756ee4e62d7e37` |
| libavahi-common-data | 0.8-16 | 112284 | `a3c0cb1326ed60cbbef133c31af28759f7a922d886d001a138d52bbf0af908d6` |
| libavahi-common3 | 0.8-16 | 44224 | `fb092fc55f1c7f3db0ac64467f30ebae8145543570b8e99f17ce84cf1dd28bb6` |
| libblkid1 | 2.41.5-0+deb13u1 | 171612 | `81535f3c2c0efc732965907c8749103a0a26377c761622c9ce39b4c92dcde52f` |
| libbrotli1 | 1.1.0-2+deb13u1 | 303640 | `db46824c60fee46aff3cc0be3e5f736bc606cae669b1fb17516a41e8073251a9` |
| libbsd0 | 0.12.2-2 | 130968 | `e5a85986fa6bec3307ab1bc860736b478b331882bc45e17675a7bdf88eecb43a` |
| libbz2-1.0 | 1.0.8-6 | 37912 | `cba4cda04244b5e481bb15524bc3c983a7d1b6f330013b9b381706a2fcb65310` |
| libc6 | 2.41-12+deb13u5 | 2850108 | `b59b0625cd1a791375d40dab23a4d5d3d0641e3d0a773501becdc3725b7f99cf` |
| libcairo-gobject2 | 1.18.4-1+b1 | 130284 | `4fcd432ebe8f93599bd05426f304e2f70409aad271fc6b4b3a2c6243c99c377c` |
| libcairo2 | 1.18.4-1+b1 | 537556 | `01390b049661e4cc8bd39cef78b41c2587d4035619d3b00d6c7846f43d80bbba` |
| libcap2 | 1:2.75-10+deb13u1+b3 | 28988 | `89fc4d34fc7a28ad6f0fcd0c561ab253b9dedf6f77f5a000b47c276c8295bf67` |
| libcloudproviders0 | 0.3.6-2 | 29232 | `a626bb23ed9ebc4bc3ce446b552048de63d76768bf0fb492754965c5ee28a7e4` |
| libcolord2 | 1.4.7-3 | 139204 | `f11fd3b492781122edf0790f1e1fe24c51a41c67d4bb76cff84a9426c5654fa7` |
| libcom-err2 | 1.47.2-3+b12 | 25036 | `bd43e020b8fed399db3eebf098111f10fba4c436fff99ccad72cc7e27c9764ec` |
| libcups2t64 | 2.4.10-3+deb13u2 | 251548 | `278c57da32afceec1f406869e790b29f40c75b02bb8e512dd903d5a5264df9d2` |
| libdatrie1 | 0.2.13-3+b1 | 38132 | `339eb88f23d72b8f0b7b1aebcefbab6de600d97b88bc6222dd8aad11d2ca9051` |
| libdbus-1-3 | 1.16.2-2 | 177904 | `bbcb711daff7e104b5f80f9b05475b6142674bfe65518a36a56e96a91068a3f5` |
| libdeflate0 | 1.23-2 | 47344 | `5fe37fb79d53f5c91da6ba3ac4c1a8453e1f2b1ff0e0ea45189c5338bbfdbf82` |
| libdrm-amdgpu1 | 2.4.124-2 | 22632 | `c1d97a5e32e2bc68e833b8abeae026b6306198e87ee4396a7ffecd4779caefbf` |
| libdrm-intel1 | 2.4.124-2 | 64104 | `188ab1fd74c838b3c8055d62107351e16a4bb7a25d39c30bbb9aac30ddd37238` |
| libdrm2 | 2.4.124-2 | 39032 | `fe2276901c7cd7b8079de63072d37fe1cbeb4eb001a3bc1f1d662ad89aa0890e` |
| libedit2 | 3.1-20250104-1 | 93832 | `b002ea172b9c1e34a67bc497c523c67bb74c3f0a4e98113cb083990a1f1d3bfe` |
| libegl-mesa0 | 25.0.7-2+deb13u1 | 128456 | `0ddebd7e91b048aac812611d6bd008343386cb140b51e5e66df74c6b6263be65` |
| libegl1 | 1.7.0-1+b2 | 34588 | `62e7bc8ccd47a60e55aad17f83d8d474310d782eb8589bbce2ab714c31712406` |
| libelf1t64 | 0.192-4 | 189408 | `94497b7e17b6f574a0605b380d454e20d3f01a9c63b70c2a2263f679d30053e1` |
| libepoxy0 | 1.5.10-2 | 192728 | `4c4c8024f2175086de65bca9fdc3fbb967f2863ebf249d489c66d0c8103dd3a3` |
| libexpat1 | 2.9.0-1~deb13u1 | 125744 | `feff874772cae904ae4d24e917b35664952bec4b4ae9100a4edda5a7fa746832` |
| libffi8 | 3.4.8-2 | 24144 | `0ebdc340de33333639c3c63874cd4b15ac2e83dfa1ef3053b7eefaf4919f4f68` |
| libflac14 | 1.5.0+ds-2 | 209588 | `658b9f77d35638caf75dfaea4f6d5cde196104d5662f0776e23d7cc450bd4cb5` |
| libfontconfig1 | 2.15.0-2.3 | 391576 | `7ae91ec59857cc8e375eb2bdd371a4a69daea38f7787d06d474a847867d852b1` |
| libfreetype6 | 2.13.3+dfsg-1+deb13u2 | 452256 | `b57a449c874f2cc126a48149daa27b8d1a8935fbf1609ccfe28ca1610d00ee29` |
| libfribidi0 | 1.0.16-1 | 26484 | `f8c35ec8606d0843bd3cf020c6cfa39ddfe717ec58ed826b5855ba9927eb0d55` |
| libgbm1 | 25.0.7-2+deb13u1 | 44592 | `31fb6d76b9ceaf13848fa617df53f85f62626b4fe7464a93811c720af6d5f2dd` |
| libgcc-s1 | 14.2.0-19 | 72772 | `3c71917b490d1a17aed43196a2787a256ecf060526cdb20216a74bedc061b150` |
| libgdk-pixbuf-2.0-0 | 2.42.12+dfsg-4+deb13u1 | 141088 | `94150fb955b2d3a9a5e054e31c5a4b048bad4a479207e86cde46fbc975c838b4` |
| libgdk-pixbuf2.0-common | 2.42.12+dfsg-4+deb13u1 | 311852 | `9f0c64e33cf5bb3226a5a6ddf630dd76530596e476e6b47a8b27da444ff43a03` |
| libgl1 | 1.7.0-1+b2 | 89504 | `87fa2f6e5abaed4ed385fac879c8dd735af719ee2300222d901793c66e041678` |
| libgl1-mesa-dri | 25.0.7-2+deb13u1 | 46240 | `722fad9944bdfd29eb6421576331a2697f83bc4b3551d693edb7aefdde6bb198` |
| libgles2 | 1.7.0-1+b2 | 17256 | `e12c18aa77939d122ee1dea520ba0440b97dc19200b7396e03dff03a3ece74c1` |
| libglib2.0-0t64 | 2.84.4-3~deb13u5 | 1521120 | `e2baf92c57d1db1753e5781a61450d9a01e7833c7bd2dfe87776a6811c11ecc2` |
| libglvnd0 | 1.7.0-1+b2 | 51960 | `887f74008166549ce9e100c906aa937e95d6e5ce1c8d86efe8c95fd953359b9c` |
| libglx-mesa0 | 25.0.7-2+deb13u1 | 143408 | `2e6ab57de9931e890621d3ade04213b06e7142a4ae8a72a1756c44d0271aaeb7` |
| libglx0 | 1.7.0-1+b2 | 34892 | `2721fdca0fe3bd963cb39482eabc253af52b88f4a7f6dbb69e475549daf5af3b` |
| libgmp10 | 2:6.3.0+dfsg-3 | 560220 | `d0d0265eb01770f17afd0f7c8c0622f80479dcfbbe13653a0debeec61464e622` |
| libgnutls30t64 | 3.8.9-3+deb13u4 | 1469024 | `18a8bdfd91c7e3bcb01719d55a2b56849c7160b34f1f52b1c4fdfdd41bf1352b` |
| libgraphite2-3 | 1.3.14-2+deb13u1 | 75172 | `1769ba3ed3c1fc75b7fbe02678e32aa24391205813eceef4e1e3500015d12ee3` |
| libgssapi-krb5-2 | 1.21.3-5+deb13u1 | 138356 | `30847c1fde4240567d7ed3aeab4f655dd591203758b857e85e824045aae70299` |
| libgtk-3-0t64 | 3.24.49-3 | 2768812 | `4aa8828f01365f937f3bf69f812c8107ee4c8a2b208ffdd7656e8de5de81d98f` |
| libharfbuzz0b | harfbuzz 10.2 (patch level 0), Debian revision 1+deb13u1 | 478952 | `932165b933e5eb633293afe984a983ebe89cb27c923ce7208626f1da6c0c7941` |
| libhogweed6t64 | 3.10.1-1 | 335240 | `b059ed155115ac09da295322de48ee1ed58ef5fa45edcc9e12ff0e94636ef25f` |
| libidn2-0 | 2.3.8-2 | 109096 | `90b039bcdc4578f8e1c4935adf8dbb525e36a164deefdbbb8c45bac347d48278` |
| libjbig0 | 2.1-6.1+b2 | 32116 | `95cbc44561651e1b3385454df08e8f2efe84498f6963a85259be2cc2fe798709` |
| libjpeg62-turbo | 1:2.1.5-4 | 168152 | `5504299ad0e3c0a9ca9f962a68a650a040db52f9f416a109e74df48d55601d3f` |
| libk5crypto3 | 1.21.3-5+deb13u1 | 81152 | `7da07ee674b47f1f0be7cc89317c25310086a1f1761217d0f72e6ae2c5a69b84` |
| libkeyutils1 | 1.6.3-6 | 9456 | `0b11ad17be0300b63ad4eeb4c6450fed24d34b7b740f23e5363dcb29ee6d5eba` |
| libkrb5-3 | 1.21.3-5+deb13u1 | 326056 | `47d71d6a7f2e59b9bae5f89602397594805113b95889ad18fa703cd53abafc97` |
| libkrb5support0 | 1.21.3-5+deb13u1 | 33124 | `3a0acd8b37955c0e102c756b52c97df2a31f67b96453c35dab70df218d309117` |
| liblcms2-2 | 2.16-2+deb13u2 | 160264 | `32e53c2002ccea8c60c02779bea0ba49ac132fef702988a30d64af79b6617806` |
| liblerc4 | 4.0.0+ds-5 | 182976 | `2e0c13c0ddbde12968c2c713c2e0474a5b78e90d5216031256a725e8c76aa31c` |
| libllvm19 | 1:19.1.7-3+b1 | 25978316 | `db0d614d61345ca710fb73e75105f1ec6e38898fa7b3aa99fa7eb7d8b0a11d57` |
| liblzma5 | 5.8.1-1+deb13u2 | 309696 | `b38acab30f295bf1066a6632e31cbd0a1980f2924b38040cda131d5dea5384ec` |
| libmd0 | 1.1.0-2+b1 | 36272 | `7244ec3839b61fac0c1884fe08aaa040f26e8f1f35f1f5d3482eacefd30d1b44` |
| libmount1 | 2.41.5-0+deb13u1 | 210408 | `6d00f45f2e80e078e906e3eedecd3ba6913e39fef49bff361ee583f17f00ec05` |
| libmp3lame0 | 3.100-6+b3 | 362660 | `3867319c9fbbc8cc25f2d1dc1d75d13548c84c37fa709c1ac9ca02ac051b63ab` |
| libmpg123-0t64 | 1.32.10-1+deb13u1 | 149184 | `31fa6ef638f1fdbe198faee0b6fe50d9dd468077f8247cc3dbf6b2250abb6101` |
| libnettle8t64 | 3.10.1-1 | 305436 | `1b03d4a9cd9c8143ba50fe6396f36937e901a317d492d179f4596862c1731cfe` |
| libnotify4 | 0.8.6-1 | 26648 | `6f2beb5a20e948247c0c62aba87a7a2cece07c10e09978d1039b3cad2fa16951` |
| libnspr4 | 2:4.36-1 | 109800 | `87fc2039ee89cff2b8010fa9535706b1def40031acfc52bf12197dcb3cb7b064` |
| libnss3 | 2:3.110-1+deb13u5 | 1392784 | `7059839165c39e734ff59c712fde83ef5ea01328872819dfbabd1c08e75f3116` |
| libogg0 | 1.3.5-3+b2 | 23812 | `911aec914f5bda0788164ff8068b682537378bf8d407b1d6c1b377522f96b83b` |
| libopus0 | 1.5.2-2 | 2851932 | `794056db33d71b2ac4bd8b5a4eb23b627bcb8a49d123c33b6e841a996253a067` |
| libp11-kit0 | 0.25.5-3 | 425240 | `784bf2063e166c8bc851a32623b74ebd85c499043a9d57c5bbd64fa63447f45a` |
| libpango-1.0-0 | 1.56.3-1 | 226324 | `4fa38472696d2ddb10bfc9a4692a9446e8478fdb1f48c769a609fc9fec3adfc5` |
| libpangocairo-1.0-0 | 1.56.3-1 | 35748 | `6994729c5b7a9649661ec078cf039991f22eff44600543aa917894f83c89cd05` |
| libpangoft2-1.0-0 | 1.56.3-1 | 55568 | `b506cf66f78ddf542ddb4bb4a68b3d748d41caa6e190e4480430a6630c1e5105` |
| libpciaccess0 | 0.17-3+b3 | 51920 | `d9a0091071635a84e837051e4813005ac445071731becea28fba4d9806df5252` |
| libpcre2-8-0 | 10.46-1~deb13u3 | 299148 | `e226f661d918f04daf38cdbc4806b7ed7d6ef95c7eb0ade692fc350e31970040` |
| libpixman-1-0 | 0.44.0-3 | 247888 | `3862c87596f6b4b60fc916395fd69aa10af28a875a8e5c081a8cf30ddd120bd6` |
| libpng16-16t64 | 1.6.48-1+deb13u6 | 283368 | `0f8034d1c2547760430c81e8d87e5d6acd533a3493c80cf76dbecd0343b6773c` |
| libpulse0 | 17.0+dfsg1-2+b1 | 275632 | `786aca79119cb249562708fd24dcdf817604cfe75bbfcb8cda3464042e17f40e` |
| libselinux1 | 3.8.1-1 | 84680 | `68bb8d32bd8d6d7d2f5952a169db03d1484b46ae1e52abccdec42a19dccea5d5` |
| libsensors-config | 1:3.6.2-2 | 16236 | `3056da80c7d963af795dab480ab6f6f4b154ad4ac39f522dc52d17c834fea253` |
| libsensors5 | 1:3.6.2-2 | 37492 | `f0a994a6d7cfa695dea5343d0d1ba7eed796c0ad920c7282998b95f60049c4f6` |
| libsharpyuv0 | 1.5.0-0.1 | 115612 | `51934833d909588f7761fd84362114e90d8d2d38af57edf5df5c4a705e037547` |
| libsndfile1 | 1.2.2-2+deb13u1 | 199172 | `d92263a045554e6f39c6b1c2ee4cca44a3248d9b9339301ff195969bf84b75eb` |
| libsqlite3-0 | 3.46.1-7+deb13u2 | 914584 | `0a459adaffd901109f7811ab65f58e7a957b4907d05539cf3d1184efdcde0468` |
| libssl3t64 | 3.5.9-1~deb13u1 | 2464736 | `ffefb9af363e0e4592251b2533eb06453c8e470f7772e40263c4b2129251a6d5` |
| libstdc++6 | 14.2.0-19 | 713628 | `ab1fa05837aa7a92aae748fd07a18a35f7d18bb4a71c4724fe2bbf0e32089de0` |
| libsystemd0 | 257.13-1~deb13u1 | 454648 | `ab0d4127b5e46e6f8c015a1db15a62ba9ae274cdefa150083adf90ada0600ea1` |
| libtasn1-6 | 4.20.0-2+deb13u1 | 50112 | `23fec6e06583ce2bad9b2c04c9b485e90440e259b1abf8677cd80d3ce60831ad` |
| libthai-data | 0.1.29-2 | 167504 | `fd38d40602834d510a29140bd27fd48485105e834f03dccab1c02e2edaa794dd` |
| libthai0 | 0.1.29-2+b1 | 49420 | `e6364c07aeeffe9a95f267061d9df168e48e9dc9126c3b40e19dc829f67702a7` |
| libtiff6 | 4.7.0-3+deb13u3 | 345492 | `6bb2038f36817ae1ee6d33df03917b21835dcc2e0f3e3e80a71390e83c171173` |
| libtinfo6 | 6.5+20250216-2 | 348380 | `8b9f6a7983e9418564e48a627518de4c03917b56efe68d7f3e93bd8fffa1cc10` |
| libudev1 | 257.13-1~deb13u1 | 152300 | `5d41c284f5a93b05bc7d648b61a02dd2bb9ff05b2261ad1a8b7d96044a0cfa88` |
| libunistring5 | 1.3-2 | 476768 | `6dd3490bef06ea1096f32d10766b7e016cf579bfae8451d1b7df15ce05b8aa46` |
| libvorbis0a | 1.3.7-3 | 89960 | `0465f7f602f7b00965e58e7273b5876060ab7946f0452a9f95d979046932cc42` |
| libvorbisenc2 | 1.3.7-3 | 75432 | `5fbbf06a5b196235aa2753cd12bbe7f843328571d368f15b1c337578e29f73a2` |
| libvulkan1 | 1.4.309.0-1 | 130128 | `f47da79cd140264fe21cceb08bc87a71bc7fec05819e4a421f3f518d21101a37` |
| libwayland-client0 | 1.23.1-3 | 26816 | `d1607e1db1a7c5378a2e5c6ae7b20f64dc6acf134f953d84a7f5204b74339f33` |
| libwayland-cursor0 | 1.23.1-3 | 11880 | `26fccae2b1228744de0cad6c688550b8d13cd4e8d4ccf0cfdae015634ece673f` |
| libwayland-egl1 | 1.23.1-3 | 5860 | `7c5c3429028b39b9432792db08cb218c43891df439ebc648b83ebee676a80ec5` |
| libwayland-server0 | 1.23.1-3 | 34432 | `2967212bd582e0dffca443fdc44f4c660e7368d41f7ee3a7f6314e0c3abfe9ea` |
| libwebp7 | 1.5.0-0.1 | 317856 | `c749744b04abdd1426b0c7718e516362c03a557c5151662092d6d4f2cef6e7c1` |
| libx11-6 | 2:1.8.12-1 | 815292 | `b5a3fd3bf8c8fd0364bfb9bea00dcba7fc301229bd02dded084632d31f5b0fb3` |
| libx11-xcb1 | 2:1.8.12-1 | 247128 | `e05f94d21a932fba5b09b9b13d99df776b155d3bc792c0e294451df9ffe1ba25` |
| libxau6 | 1:1.0.11-1 | 20392 | `689a9f0e0ba3e2c65431f864871e303ee904de69dd28abfc462663fae030227f` |
| libxcb-dri3-0 | 1.17.0-2+b1 | 106892 | `f446d42fb5fcebbb3e347368ba83616769fdb271d85b2f49048e337f3163d267` |
| libxcb-glx0 | 1.17.0-2+b1 | 122380 | `cc59a3fa1c4ce376c3a32798179950810bd7b9be9a35bc76de1f5b5e7cc3925e` |
| libxcb-present0 | 1.17.0-2+b1 | 105612 | `db95ea4630c55bd7f3281cb60ccf75b1627ef2f4399e1939f8f6161e584a92fb` |
| libxcb-randr0 | 1.17.0-2+b1 | 116736 | `f5d9fe5fdf797918f81f0abf6cfd4270bd54659540cddb4da709ab7154523214` |
| libxcb-render0 | 1.17.0-2+b1 | 115100 | `7f6e36978e0f70a590fbad4042a692c70b50ca7cbcdc53fa7e9d9ab87933acc6` |
| libxcb-shm0 | 1.17.0-2+b1 | 105284 | `d1777a813f484e89f3dcaadd1d5f2b1a13e9313b6bf70eded16d8ce743208fef` |
| libxcb-sync1 | 1.17.0-2+b1 | 108688 | `0ce4770ed1505be9ddc6473045e4662d062aff2f3077ee684265f01cfb543559` |
| libxcb-xfixes0 | 1.17.0-2+b1 | 109288 | `f9c1aafc18bf9e4662e34bbaf3bb00f1f4e8c2fc1dd786fdfb6cb9cb6c64fae7` |
| libxcb1 | 1.17.0-2+b1 | 144340 | `5c222a72d11b866447da31693254f738430726e3e065a384e82687b2fd2f978b` |
| libxcomposite1 | 1:0.4.6-1 | 16348 | `20e3c1d9b2135f0c8c4246a9fd26a51a57d5850c3b36ecc173c45d6be7328af3` |
| libxcursor1 | 1:1.2.3-1 | 39732 | `bb0dbf58b804faaa74ed9efdae61c4b14bb0b4855680798f63e5ca6a4954976b` |
| libxdamage1 | 1:1.1.6-1+b2 | 15460 | `e51e43f23f3befbc1f9408271f4df6773d37caece9ce7e1f38abade382f7fbf7` |
| libxdmcp6 | 1:1.1.5-1 | 27756 | `0740dc760916b2008b45417a42a8fd7dd5de370fb57d31373f15034cda8acf0b` |
| libxext6 | 2:1.3.4-1+b3 | 50448 | `fc618ec40465e5ce48622606299cb47833efc3fb235ba15543b81f850722f443` |
| libxfixes3 | 1:6.0.0-2+b4 | 20228 | `3fdd95d86d8e9d63e11f52070935c8f9f912c36aa3b17338d969f7685f3ed4fb` |
| libxi6 | 2:1.8.2-1 | 78896 | `093d0903f35bb7a9f6815180ee040e6951fecf9b66c128cd72f064710210606e` |
| libxinerama1 | 2:1.1.4-3+b4 | 15992 | `49d4e1628960407b8be2880a42428e7629801715a8a5697d42c0b0ca0a479911` |
| libxkbcommon0 | 1.7.0-2 | 112700 | `f75ee544f55acc6a271debfab3ea4ae0458afc89d81cfe1a71137e07d4895b86` |
| libxml2 | 2.12.7+dfsg+really2.9.14-2.1+deb13u3 | 699724 | `e0c6b63ce4602a036a526f60fe5e6c1586710688058d98fc1001b9b3147b7efd` |
| libxrandr2 | 2:1.5.4-1+b3 | 36312 | `11e3490de93a8bbee3daba719cb8e1325a26fb3c125525c34bdcb7deb05eb9b2` |
| libxrender1 | 1:0.9.12-1 | 27896 | `9d042dfd5e613be1e02e6ddd0c5c4adef19c5eb08f6db838c2eba672c496dca4` |
| libxshmfence1 | 1.3.3-1 | 10884 | `7b339e9e5b2349723d35af4df89bcc7aa456bbdf8ba1754358f9b44c3fe1f964` |
| libxxf86vm1 | 1:1.1.4-1+b4 | 19320 | `f9f8487e536293e7ecf91fe7feb14e97e02a3aa652e207c661442dce775d3b14` |
| libz3-4 | 4.13.3-1 | 8560036 | `71383373523ef62d47eccf660cf6535c3febcbb3f88e54cb7a43124014b57359` |
| libzstd1 | 1.5.7+dfsg-1 | 303836 | `2f6a2aeacfc925eba8b00ac9139bc4bfccf8cacb09eb93de067074b26948eef9` |
| mesa-libgallium | 25.0.7-2+deb13u1 | 9630224 | `3e610f29321cdcc61337c86e6b4031ff60f0c9915fe19e6a862ac06480620ff4` |
| zlib1g | 1:1.3.dfsg+really1.3.1-1+deb13u1 | 88720 | `8c27c342230503b73dfde629642c3b352e87b554e06d60cf58772f236a305ceb` |

79,918,140 bytes in all.

## Debian 13.8 (trixie) for amd64: Mesa (`lib-debian-gpu`)

The package `lib-debian-gpu` ([gpu-unified.md](gpu-unified.md)) carries Debian's Mesa for Discord and Chrome. [`tools/discord/mesadebs.py`](../tools/discord/mesadebs.py)
fetches and checks the packages; the files are unpacked with Python's tarfile, no install script is run, and nothing of the packages runs on the PC that
fetches them.

- **The indexes:** `dists/trixie/InRelease` (13.8, the same as above, with Packages.xz
  `be3d7d96a040eda0505c1808cccc67f183bbc05dff0842c50f88e6c396557412`), `trixie-updates` and `trixie-security` (security.debian.org); a package's newest
  version of the three counts.
- **The signatures:** mesadebs.py checks them itself, so it needs no gpg (OpenPGP v4, RSA with PKCS#1 v1.5, SHA-256), with the keys from
  `https://ftp-master.debian.org/keys/` (`archive-key-12.asc`, `-13`, `-12-security`, `-13-security`). A subkey counts only with a good binding
  signature by its primary key. Each index had two good signatures:
  - trixie and trixie-updates: by the archive keys 12 and 13, with the subkeys `4CB50190…E131` and `B8E5F131…2265`, the same as above;
  - trixie-security: by the security archive keys 12 (`05AB90340C0C5E797F44A8C8254CF3B5AEC0A8F0`, subkey `B0CAB926…C7A8`) and 13
    (`5E04A1E3223A19A20706E20F9904613D4CCE68C6`, subkey `89C87ACE…BA95`).

  The primary keys' fingerprints are the ones https://ftp-master.debian.org/keys.html states; the archive keys' agree with the gpgv check above. A changed
  byte in the text, or the wrong set of keys, is refused.
- **The packages:** each Packages.xz by the SHA-256 and size in its InRelease, and each package by the SHA-256 in Packages. Where the table above has the
  same version, its hash agreed: 28 of 30.
- **Their dependencies:** the packages that lib-debian carries already were not fetched: libc6, libstdc++6, libgcc-s1, zlib1g, libx11-6, libx11-xcb1,
  libxcb1, libxcb-shm0, libwayland-client0, libexpat1, libdrm2, libffi8, libudev1.

| Package | Version | Bytes | SHA-256 | |
| libbsd0 | 0.12.2-2 | 130968 | `e5a85986fa6bec3307ab1bc860736b478b331882bc45e17675a7bdf88eecb43a` | the same as above |
| libdrm-amdgpu1 | 2.4.124-2 | 22632 | `c1d97a5e32e2bc68e833b8abeae026b6306198e87ee4396a7ffecd4779caefbf` | the same as above |
| libdrm-intel1 | 2.4.124-2 | 64104 | `188ab1fd74c838b3c8055d62107351e16a4bb7a25d39c30bbb9aac30ddd37238` | the same as above |
| libedit2 | 3.1-20250104-1 | 93832 | `b002ea172b9c1e34a67bc497c523c67bb74c3f0a4e98113cb083990a1f1d3bfe` | the same as above |
| libegl-mesa0 | 25.0.7-2+deb13u1 | 128456 | `0ddebd7e91b048aac812611d6bd008343386cb140b51e5e66df74c6b6263be65` | the same as above |
| libegl1 | 1.7.0-1+b2 | 34588 | `62e7bc8ccd47a60e55aad17f83d8d474310d782eb8589bbce2ab714c31712406` | the same as above |
| libelf1t64 | 0.192-4 | 189408 | `94497b7e17b6f574a0605b380d454e20d3f01a9c63b70c2a2263f679d30053e1` | the same as above |
| libgbm1 | 25.0.7-2+deb13u1 | 44592 | `31fb6d76b9ceaf13848fa617df53f85f62626b4fe7464a93811c720af6d5f2dd` | the same as above |
| libgl1-mesa-dri | 25.0.7-2+deb13u1 | 46240 | `722fad9944bdfd29eb6421576331a2697f83bc4b3551d693edb7aefdde6bb198` | the same as above |
| libgles2 | 1.7.0-1+b2 | 17256 | `e12c18aa77939d122ee1dea520ba0440b97dc19200b7396e03dff03a3ece74c1` | the same as above |
| libglvnd0 | 1.7.0-1+b2 | 51960 | `887f74008166549ce9e100c906aa937e95d6e5ce1c8d86efe8c95fd953359b9c` | the same as above |
| libllvm19 | 1:19.1.7-3+b1 | 25978316 | `db0d614d61345ca710fb73e75105f1ec6e38898fa7b3aa99fa7eb7d8b0a11d57` | the same as above |
| liblzma5 | 5.8.1-1+deb13u2 | 309696 | `b38acab30f295bf1066a6632e31cbd0a1980f2924b38040cda131d5dea5384ec` | the same as above |
| libmd0 | 1.1.0-2+b1 | 36272 | `7244ec3839b61fac0c1884fe08aaa040f26e8f1f35f1f5d3482eacefd30d1b44` | the same as above |
| libpciaccess0 | 0.17-3+b3 | 51920 | `d9a0091071635a84e837051e4813005ac445071731becea28fba4d9806df5252` | the same as above |
| libsensors5 | 1:3.6.2-2 | 37492 | `f0a994a6d7cfa695dea5343d0d1ba7eed796c0ad920c7282998b95f60049c4f6` | the same as above |
| libtinfo6 | 6.5+20250216-2 | 348380 | `8b9f6a7983e9418564e48a627518de4c03917b56efe68d7f3e93bd8fffa1cc10` | the same as above |
| libvulkan1 | 1.4.309.0-1 | 130128 | `f47da79cd140264fe21cceb08bc87a71bc7fec05819e4a421f3f518d21101a37` | the same as above |
| libwayland-server0 | 1.23.1-3 | 34432 | `2967212bd582e0dffca443fdc44f4c660e7368d41f7ee3a7f6314e0c3abfe9ea` | the same as above |
| libxcb-dri3-0 | 1.17.0-2+b1 | 106892 | `f446d42fb5fcebbb3e347368ba83616769fdb271d85b2f49048e337f3163d267` | the same as above |
| libxcb-present0 | 1.17.0-2+b1 | 105612 | `db95ea4630c55bd7f3281cb60ccf75b1627ef2f4399e1939f8f6161e584a92fb` | the same as above |
| libxcb-randr0 | 1.17.0-2+b1 | 116736 | `f5d9fe5fdf797918f81f0abf6cfd4270bd54659540cddb4da709ab7154523214` | the same as above |
| libxcb-sync1 | 1.17.0-2+b1 | 108688 | `0ce4770ed1505be9ddc6473045e4662d062aff2f3077ee684265f01cfb543559` | the same as above |
| libxcb-xfixes0 | 1.17.0-2+b1 | 109288 | `f9c1aafc18bf9e4662e34bbaf3bb00f1f4e8c2fc1dd786fdfb6cb9cb6c64fae7` | the same as above |
| libxml2 | 2.12.7+dfsg+really2.9.14-2.1+deb13u3 | 699724 | `e0c6b63ce4602a036a526f60fe5e6c1586710688058d98fc1001b9b3147b7efd` | the same as above |
| libxshmfence1 | 1.3.3-1 | 10884 | `7b339e9e5b2349723d35af4df89bcc7aa456bbdf8ba1754358f9b44c3fe1f964` | the same as above |
| libz3-4 | 4.13.3-1 | 8560036 | `71383373523ef62d47eccf660cf6535c3febcbb3f88e54cb7a43124014b57359` | the same as above |
| libzstd1 | 1.5.7+dfsg-1+deb13u1 | 304140 | `23a6f8a774d5dceda5f759b4ecdcdd652dfbefbf8271912e6a7ab0ee3250dc75` | new, trixie-security |
| mesa-libgallium | 25.0.7-2+deb13u1 | 9630224 | `3e610f29321cdcc61337c86e6b4031ff60f0c9915fe19e6a862ac06480620ff4` | the same as above |
| mesa-vulkan-drivers | 25.0.7-2+deb13u1 | 14185752 | `caf2f7d296b7522efe74e40a74bce762a3ce84c33b53b5e54e1248ac2e0a13a5` | new, trixie |

61,688,648 bytes in all.

## Windscribe's own app

The package for Windscribe's own Linux app adds 23 more Debian libraries in `/opt/windscribe/lib`, checked the same way. They are listed in
[vpn.md](vpn.md).
