# Project Zero — Release Provenance Manifest

> **Issued:** 2026-12-05 by the engineering lead, against public repository `github.com/VictoryX-dev/ProjectZero` at `master` = `7c86ca9695ffc4e8ff84e8afcaee925b0e83d705`.
> **Purpose:** Milestones are developed and verified in an engineering repository and then published. Publication changes file bytes (licence headers, line endings) and therefore commit hashes. This manifest links every engineering baseline to its public equivalent and states how anyone can check that the two are the same software.
> **Scope:** Milestones 1–10. A new row is added when a milestone is published; existing rows are never edited.

---

## 1. Manifest

All hashes are full SHA-1 object names. "Public tag object" is the annotated tag; "public commit" is the commit it points to. The **build-input digest** is defined in section 3 and is identical for the engineering and the public commit of every row.

| Tag | Engineering commit | Public commit | Public tag object | Build-input digest (SHA-256) | Build-input files | Other common files: identical / EOL only / licence header | Sanitized docs | Private files removed | Presentation files added |
| :--- | :--- | :--- | :--- | :--- | ---: | :---: | ---: | ---: | ---: |
| `v0.1.0-foundation-zero` | `99d8dcf77804ee3741d19d4b44fa2af03bfdd47e` | `be44ce12e3f58f56bc10e4ea315afa8e4650ce94` | `e0e5586d876e58eda8d6a969a759de80d44b91a6` | `7a78129e007675339ae48d77de45d877939c0ee3849241be8b3c2fdacaf64e52` | 23 | 0 / 29 / 0 | 5 | 1 | 0 |
| `v0.2.0-memory-core` | `f2e5a43fab07a4b12ad5f898e8ac9f6a51b8d0bb` | `07e44e7f1dd66cbd638a484870195f780a84a84c` | `e0ab07c10d328aa3c40b7a96726d2a96d63e1210` | `509e1b69992b4d090d26693074163dc989866f971b714ad98b4493be92f66750` | 43 | 0 / 49 / 0 | 8 | 1 | 0 |
| `v0.3.0-native-execution` | `4412337fe360d2a19c50d8c0b52bb03a3378958e` | `172fddee56cd562e3d73b06d2f69b37eae23a078` | `921619924cdb4a0f0e50702fdc0d3246073d774e` | `9a922b5a0f1f92b2831f9f75cf115b06813f4b143ff42087f8d5f1b57b2c0cdb` | 81 | 0 / 87 / 0 | 11 | 1 | 0 |
| `v0.4.0-kernel-compatibility` | `be7c06780cc47dce3605cb32b3659179e289cb53` | `58091da14bfa35575c3df5e46136371480483073` | `d4f184c6620cda834ce46a3f80f39a3daa2ade14` | `501211b39c9ccdeb0dcc91ba5be4703dc2c364b880166161d9179d4e82e8bf7d` | 104 | 0 / 110 / 0 | 14 | 1 | 0 |
| `v0.5.0-graphics-foundation` | `c1c168416ae6c4115a89a71073dec138ba7f44b8` | `a1c63b590b67c23771c69eb2000c5e6296ab093f` | `d162db2c0e275849c79092a5dc3aef0a10da2d8a` | `30b0182d03344455967793bd929b249200794f0f391d0f29729e061ba911b6a4` | 127 | 0 / 7 / 126 | 17 | 1 | 19 |
| `v0.6.0-graphics-execution` | `46c7b92fac719c0cbcc142b804f4c61170e5d4ab` | `de7d8a4e6f2a6bde8c9b090f4dabf3c4f19e3af4` | `ed98fd3bbfcc674c5b1bdcd611f78030b9ebf2b4` | `bdcf7d59fae31cc6667bb2c9825797b7c66f1756b8c056173ca2bc3e3dcc6af3` | 153 | 3 / 8 / 152 | 20 | 1 | 19 |
| `v0.7.0-scale-compatibility` | `7e831881e2204615f2e1370b44c0479217a8a427` | `ab8b99a399bc78eff5b3c7b9c45bd10a22f91580` | `55b8e4a655e2eadae47dae69350a8bbd59c9d5ed` | `af7d06bbada8985518e4e4aa85d37a9a613da9bb05eda0eb7af6e42479593997` | 175 | 5 / 10 / 174 | 23 | 1 | 19 |
| `v0.8.0-translation-compat` | `2a7b71d26b27d42a615de14c51f94f5348f5860f` | `267d7ff937a7286f75c5d6aa8d3f868bedeb2ad7` | `4207036d373687965c0f70f26b7230157166090d` | `97433cf7b33c5c9ca86642f3af20fa880f8ebf72a0a5dd24494e19625740f5d9` | 200 | 7 / 12 / 199 | 26 | 1 | 19 |
| `v0.9.0-external-compat` | `b99a3c249ec726653688a4358144eb99381f5f7c` | `2b51ce6e7a5f702eeaef628f34e4b6e19e5d666a` | `0845ed1431c923eced6f4519a9a9ebea71252c71` | `fc7693742e717cdbd5f3f3c77fb87026bb7c4ded668ac1a8641b9f900d64cc3c` | 224 | 9 / 15 / 223 | 28 | 1 | 19 |
| `v0.10.0-dxr-complete` | `e1a57ac263c56a879af45d5c3fb366949f456d7a` | `028e9c0fe3d283b984ab3dfdadd98b2888208ffc` | `9e27e2f349d73f0fe625e86dbb1b8bd21609c29a` | `a0c29bb23f9001643f5f6df20ea047c38add2e3b60073520e223355370b647e1` | 243 | 11 / 19 / 242 | 30 | 1 | 19 |

The three "other common files" numbers count every file present on both sides (build inputs and the rest) by how it differs. The engineering commits are not public; their hashes are recorded so that the engineering side can be audited later, and so that a public reader can see which engineering baseline a release claims to be.

Public history also contains commits that carry no tag and no runtime change: `8c171b95907eca15d5dcf4ecdb52c91e58dd2b3b` (public launch: licence, licence headers, presentation files) and one "Docs & CI" commit after each milestone from Milestone 5 onward (`ea95750`, `acfd85b`, `86bce09`, `34864b0`, `8900b45`, `7c86ca9`). Section 4 records the check that the newest of them left the build inputs untouched.

---

## 2. Permitted Publication Transformations

Publication may change an engineering baseline in exactly these ways and no others:

| ID | Transformation | Applies to | Why it cannot change runtime behaviour |
| :--- | :--- | :--- | :--- |
| **T1** | Line endings normalized (`CRLF` / `LF`) | Any text file | Every build input is source text for a compiler, assembler, shader compiler or CMake (`.cpp`, `.hpp`, `.h`, `.c`, `.asm`, `.hlsl`, `.def`, `.cmake`, `CMakeLists.txt`, `CMakePresets.json`). None of these tools gives a line terminator meaning beyond ending a line. No build input is a data file whose bytes a test reads at run time. |
| **T2** | SPDX licence comment inserted as the first line(s) | Source and build files | A whole-line comment (plus one blank line). It is placed before any code and after a shebang where one exists. |
| **T3** | Presentation files added | `README.md`, `CHANGELOG.md`, `CONTRIBUTING.md`, `SECURITY.md`, `SUPPORT.md`, `CODE_OF_CONDUCT.md`, `LICENSE`, `.github/**`, publication-only screenshots | No build target reads them. `.github/workflows` decides what CI runs, not what the software does. |
| **T4** | Private development files removed | Agent instruction files, local handover notes, local tool configuration | No build target reads them. They must never appear in public history. |
| **T5** | References to private tooling removed from prose | `docs/**`, `.gitignore` | Documentation is not a build input. `.gitignore` gains exclusion rules for T4 files. Technical content — decisions, measurements, limits, verdicts — is not altered. |

Anything else — a changed token in a source file, a build input present on one side only, a binary asset that differs — is a provenance violation and blocks publication until it is explained in this document.

**What T5 means for evidence.** Verification reports and benchmark documents are in the sanitized set. Sanitization removes workflow references (who or what produced a result), never results. Where the public and engineering text of a verification report differ, the engineering text is the original record; neither copy is edited after the fact to change a finding.

---

## 3. Reproducible Verification

`tools/verify_publication_provenance.py` implements the rules above using only `git cat-file`. It needs Python 3.10+ and a repository that contains the commits to compare.

**Build-input digest.** For every file under `src/`, `include/`, `shaders/`, `tests/`, `benchmarks/`, `cmake/`, plus `CMakeLists.txt` and `CMakePresets.json`: undo T1 and T2 (convert `CRLF` to `LF`, remove leading SPDX/copyright comment lines and the blank line after them), then take SHA-256 of the result. The digest is SHA-256 over the sorted list of `path NUL content-hash LF`. Two commits with equal digests have the same build inputs once T1 and T2 are undone.

**Anyone, from the public repository alone:**

```
python tools/verify_publication_provenance.py --repo <clone>/.git --digest v0.10.0-dxr-complete
```

The printed digest must equal the manifest value for that tag. This shows that the published build inputs are the ones the engineering lead attested to; it does not, by itself, prove what the engineering commit contained.

**Engineering lead, with both histories available** (public repository cloned, engineering tags fetched into a separate ref namespace so that the two sets of tags cannot be confused or pushed):

```
git clone --bare https://github.com/VictoryX-dev/ProjectZero pub.git
git --git-dir pub.git fetch <engineering repo> "+refs/tags/*:refs/private/tags/*"
python tools/verify_publication_provenance.py --repo pub.git \
    --engineering refs/private/tags/<tag> --public refs/tags/<tag>
```

The script exits non-zero unless every difference is one of T1–T5: files only on the engineering side must be private development files, files only on the public side must be presentation files, build inputs must be equal after T1/T2, and remaining differences are allowed only under `docs/` and in `.gitignore`.

**Result recorded 2026-12-05:** all ten rows of section 1 pass with zero violations. The file-count columns of the manifest are the script's output.

---

## 4. Additional Checks Recorded With This Manifest

- **Public `master` after the last docs commit.** The build-input digest of `7c86ca9695ffc4e8ff84e8afcaee925b0e83d705` equals the `v0.10.0-dxr-complete` value (`a0c29bb2…b647e1`): the Milestone 10 "Docs & CI" commit changed no build input.
- **Private material in public history.** Every path that has ever existed in any public commit (321 distinct paths across 17 commits) was compared against the private-file rules of T4: no match. A content search of every public commit for private tooling terms found one file, the public `.gitignore`, which names the excluded files in its exclusion rules; no private file content is present.
- **File sets at Milestone 10.** The engineering tree has 303 files and the public tree 321. The only engineering-only path is one private agent-instruction file; the 19 public-only paths are the T3 presentation files.

## 5. Limits of This Evidence

- The digest proves equality of build inputs, not equality of build outputs. Public CI builds the published tree and runs the CPU-only tests; GPU-dependent tests are executed on the engineering reference machine against the engineering tree.
- T2 is checked by removing comment lines that match an SPDX or copyright pattern at the top of a file. A header in a form the pattern does not cover would be reported as a violation, not silently accepted.
- Sanitized documents (T5) are checked for location only. Their wording is reviewed by the publication and engineering roles, not by the script.
