# Third-party notices

The Apache-2.0 license at the repository root covers original WSM code and
documentation, not third-party works. Keep upstream notices and license terms
with copies or modifications of those works. Do not remove an upstream notice
or replace it with WSM's copyright. Community media and third-party artwork
are excluded from the default source-code license unless separately stated.

## Main components

| Component | Source / reference | License and notices |
| --- | --- | --- |
| reims-vgpu, including reims-ctl/reims-util | WSM's version [awakcon1234/reims-vgpu](https://github.com/awakcon1234/reims-vgpu/tree/wsm) (branch `wsm`), based on [steelbrain/reims-vgpu](https://github.com/steelbrain/reims-vgpu) | `GPL-2.0-or-later OR LGPL-3.0-or-later`; [upstream notice](LICENSES/third-party/reims-vgpu-NOTICE.txt). QEMU and dependencies have separate terms. |
| metal2vulkan | WSM's version [awakcon1234/metal2vulkan](https://github.com/awakcon1234/metal2vulkan/tree/wsm) (branch `wsm`), based on [steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan) | `GPL-2.0-or-later OR LGPL-3.0-or-later`; [upstream notice](LICENSES/third-party/metal2vulkan-NOTICE.txt). |
| QEMU / QEMU integration | WSM's version [awakcon1234/qemu-reims-vgpu](https://github.com/awakcon1234/qemu-reims-vgpu/tree/wsm) (branch `wsm`), based on [steelbrain/qemu-reims-vgpu](https://github.com/steelbrain/qemu-reims-vgpu); the exact commits a release ships are in [QEMU-SOURCES.txt](packaging/patches/QEMU-SOURCES.txt) | [QEMU LICENSE](LICENSES/third-party/QEMU-LICENSE.txt) and [COPYING](LICENSES/third-party/QEMU-COPYING.txt). Individual files, firmware and libraries may have additional terms. |
| maclator | [linuxkid473/maclator](https://github.com/linuxkid473/maclator), local reference `2d2f5b3ea1a327b9c90872ddac7be7c6011e1ee8` | MIT; copyright Vihaan Nathan. [License](LICENSES/third-party/maclator-LICENSE.txt). |
| rebar | [OverlordDev/rebar](https://github.com/OverlordDev/rebar), local reference `4b233da0410c73cf2eb7539df545a3d5b33a74c7` | MIT; copyright OverlordDev. [License](LICENSES/third-party/rebar-LICENSE.txt). |
| Microsoft WebView2 SDK / static loader | [Microsoft.Web.WebView2](https://www.nuget.org/packages/Microsoft.Web.WebView2), build dependency `1.0.4370.26` | [Microsoft license](LICENSES/third-party/WebView2-LICENSE.txt) and [notice](LICENSES/third-party/WebView2-NOTICE.txt). |
| EDK2 firmware | [tianocore/edk2](https://github.com/tianocore/edk2) | Multiple upstream notices; packaged firmware notices are supplied as `licenses/edk2-licenses.txt`. |
| OpenCore | [acidanthera/OpenCorePkg](https://github.com/acidanthera/OpenCorePkg), acquired by runtime setup | Retains its upstream license and notices. It is not relicensed as WSM code. |

The reference revisions identify the inspected local upstream checkouts, not
a claim that every earlier or later WSM installer contains exactly those builds.
Release maintainers must record the actual upstream revisions and patches used.
Transitive Rust crates, QEMU DLLs and firmware retain their individual licenses;
this table is not an exhaustive software bill of materials.

## Redistributing a build

- Include WSM's `LICENSE`, `NOTICE`, this document and the applicable upstream
  notices and complete license texts. The packager must fail if its required
  notice bundle is missing, instead of silently omitting it.
- For GPL/LGPL components, satisfy their applicable corresponding-source and
  modification/relinking requirements. A link to an unrelated latest checkout
  is not a substitute for the sources and patches corresponding to a binary.
- Keep the QEMU source/patch references with the release. Check obligations for
  all additional dependencies and any newly bundled binaries before shipping.
- New contributions containing borrowed code must identify the original source,
  version/commit, license, copyright holder and modifications in the PR.

Full GPL-2.0, GPL-3.0 and LGPL-3.0 texts are in `LICENSES/third-party/`.
macOS itself is downloaded separately by setup; WSM's code license grants no
rights to Apple's operating system or other proprietary applications.
