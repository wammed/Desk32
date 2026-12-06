# 第三者ライセンス台帳 (Third-Party Licenses Ledger)

- **文書バージョン:** 1.2.0
- **最終更新日:** 2026-12-06
- **プロジェクト名:** Desk32
- **Desk32 自作部分ライセンス:** MIT License（第一候補・既定）
- **配布形態:** ソースコード公開のみ（Desk32側でのバイナリ再配布なし）

Desk32は第三者のソースコードをリポジトリ内にベンダリング（複製同梱）せず、外部ランタイムライブラリはすべて各Linuxディストリビューションおよびユーザー環境の共有ライブラリ（`.so` による動的リンク）として利用します（コンパイル時定義のみのヘッダオンリーインターフェースを含む）。以下にDesk32の直接依存ライブラリ、間接依存ライブラリ、および同梱アセットのライセンス情報を記録します。

---

## 1. 直接依存ライブラリ一覧 (Direct Dependencies)

| パッケージ / コンポーネント | 最低要件 | 検証バージョン (CI / 実機) | 用途 | ライセンス識別子 (SPDX) | 著作権者 / アップストリームURL | 変更有無 | リンク / 依存形態 |
|---|---|---|---|---|---|---|---|
| **Qt 6** (`Core`, `Gui`, `Qml`, `Quick`, `QuickControls2`, `Sql`) | `>= 6.8`（CMake `find_package(Qt6 6.8 REQUIRED)`） | `6.10.2` / `6.11.2` / `6.12.1`（CI・CachyOS 実機） | GUIフレームワーク、Scene Graph、Vulkan/RHI サーフェス統合、多言語化、SQLプラグインホスト | `LGPL-3.0-only OR GPL-3.0-only OR GPL-2.0-only` *（Desk32は `LGPL-3.0-only` に依拠）* | The Qt Company & Qt Project contributors<br>https://www.qt.io/ | なし (Unmodified) | 動的リンク (`.so` / システムパッケージ) |
| **libpipewire-0.3** | システムパッケージ（`pkg-config: libpipewire-0.3`） | `1.6.12`（CachyOS 実機）；ディストロ提供版（CI） | 標準音声入出力バックエンド、グラフ接続、外部インサート転送 | `MIT AND LGPL-2.1-or-later` | Wim Taymans, Red Hat, PipeWire contributors<br>https://pipewire.org/ | なし (Unmodified) | 動的リンク (`.so` / システムパッケージ) |
| **JACK (`libjack`)** | システムパッケージ（`pkg-config: jack`） | `PipeWire-JACK 1.6.12`（`pkg-config jack: 3.1612.0`、CachyOS 実機）；ディストロの `jack2` / `pipewire-jack`（CI） | プロオーディオ接続、外部ホスト連携 | `LGPL-2.1-or-later` *（PipeWire-JACK は `MIT AND LGPL-2.1-or-later`）* | Stephane Letz, Paul Davis, JACK contributors / PipeWire contributors<br>https://jackaudio.org/ | なし (Unmodified) | 動的リンク (`.so` / JACK2 または PipeWire-JACK) |
| **alsa-lib (`libasound`)** | システムパッケージ（`find_package(ALSA REQUIRED)`） | ディストロ提供版（CI および CachyOS 実機ビルドで検証済み） | ハードウェア能力取得、ALSA direct 列挙 | `LGPL-2.1-or-later` | Jaroslav Kysela, ALSA Project contributors<br>https://www.alsa-project.org/ | なし (Unmodified) | 動的リンク (`.so` / システムパッケージ) |
| **SQLite** *（Qt Sql `QSQLITE` プラグイン経由）* | システムパッケージ（`Qt6::Sql` 経由） | `3.54.1`（CachyOS 実機）；ディストロ提供版（CI） | 操作履歴（Log Tab）、レンダー連番管理 | `blessing` (Public Domain) | D. Richard Hipp, SQLite contributors<br>https://www.sqlite.org/ | なし (Unmodified) | Qt Sql `QSQLITE` プラグイン経由の動的リンク (`.so` / システムパッケージ) |
| **FFmpeg** (`libavcodec`, `libavformat`, `libavutil`, `libswresample`) | システムパッケージ（`pkg-config: libavcodec`, `libavformat`, `libavutil`, `libswresample`） | `n9.1`（CachyOS 実機：`libavcodec 63.24.100`, `libavformat 63.16.100`, `libavutil 61.19.100`, `libswresample 7.6.100`）；ディストロ提供版（CI） | マルチコーデック音声デコード、エクスポート形式変換 | `LGPL-2.1-or-later` *（ディストロ構成による GPL 適用については注記1参照）* | FFmpeg team<br>https://ffmpeg.org/ | なし (Unmodified) | 動的リンク (`.so` / システムパッケージ) |
| **libsoxr** | システムパッケージ（`pkg-config: soxr`） | `0.1.3`（CachyOS 実機）；ディストロ提供版（CI） | 高精度マルチレートPCMリサンプリング | `LGPL-2.1-or-later` | Rob Sykes, The SoX Resampler contributors<br>https://sourceforge.net/projects/soxr/ | なし (Unmodified) | 動的リンク (`.so` / システムパッケージ) |
| **TagLib** | `>= 2.0`（CMake 構成時に `FATAL_ERROR` で下限検証） | `2.3.2`（CachyOS 実機）；`>= 2.0`（CI） | 音声ファイルのタグメタデータ抽出・書き出しおよび来歴タグ (`DESK32*` / PropertyMap) | `LGPL-2.1-or-later OR MPL-1.1` | Scott Wheeler, TagLib contributors<br>https://taglib.org/ | なし (Unmodified) | 動的リンク (`.so` / システムパッケージ) |
| **Vulkan Headers** (`Vulkan::Headers`) | システムパッケージ（`find_package(Vulkan REQUIRED)`） | `1.4.363.0`（CachyOS 実機）；ディストロ提供版（CI） | Qt RHI / `QVulkanInstance` 連携用の Vulkan API ヘッダ定義 | `Apache-2.0 OR MIT` | Khronos Group contributors<br>https://www.vulkan.org/ | なし (Unmodified) | ヘッダのみ（`Vulkan::Headers` コンパイル時インターフェース。実行時の Vulkan ICD は Qt RHI が動的ロード） |

### 依存関係に関する注記

1. **FFmpeg のディストリビューション別ライセンス構成:** FFmpeg の上流既定は `LGPL-2.1-or-later` ですが、Linux ディストリビューション側のビルド構成（例：Arch Linux / CachyOS における `--enable-gpl` / `--enable-version3` 有効化ビルド、対して Fedora の `ffmpeg-free` 等）により、導入される `libav*` 共有ライブラリが `GPL-2.0-or-later` または `GPL-3.0-only` となり得ます。Desk32 はソースコード公開のみを行い、ユーザー環境のシステム FFmpeg（`.so`）を動的にリンクするため、利用者が導入したディストリビューションのパッケージ構成に従います。
2. **Qt 6 のビルド時ツールおよびテスト用コンポーネント:** `CMakeLists.txt` では上記以外に、ビルド時ツールとして `Qt6::LinguistTools`（`.ts` → `.qm` 翻訳コンパイル）および `Qt6::qsb` / `Qt6ShaderToolsTools`（ビルド時の `.frag` → `.qsb` シェーダ生成）を使用し、`tests/` 配下の単体テスト実行バイナリのみ `Qt6::Test` をリンクしています。これらは `desk32` 本体バイナリへの追加ランタイムリンクを増やすものではありません。
3. **間接依存（FFmpeg の内部依存、Desk32 は直接リンクしない）:**
   - `libFLAC`（`BSD-3-Clause`）、`libvorbisfile`（`BSD-3-Clause`）、`libopus`（`BSD-3-Clause`）は **間接依存**（FFmpeg の内部コーデック依存）であり、Desk32 本体は CMake および C++ コードからこれらを直接リンクしません。

---

## 2. プロジェクト同梱アセット・素材一覧

リポジトリ内に配置されている非ソースアセットはすべて Desk32 向けに用意されたものであり、第三者の素材集・アイコン集・プロプライエタリテクスチャの転用は含まれません。

| アセットパス | 種別 | 来歴・ライセンス | 参照 |
|---|---|---|---|
| `images/Desk32-Icon.jpeg`, `images/Desk32-Icon.svg` | アプリアイコン原案および SVG ラッパー | 生成 AI（Google Gemini）支援により Desk32 用に制作。経緯と IP デューデリジェンスを別途記録（著作権対象部分は `MIT License`） | [docs/IP_COMPLIANCE.ja.md](docs/IP_COMPLIANCE.ja.md) |
| `images/Desk32-Banner.jpeg`, `images/Desk32-Blur.png` | コンソール起動画面バナーおよびガラス背景ブラー画像 | Desk32 専用に生成・調整（著作権対象部分は `MIT License`） | [docs/IP_COMPLIANCE.ja.md](docs/IP_COMPLIANCE.ja.md) |
| `resources/ui/*.png`（計15点：`brushed_metal_tile.png`, `fader_cap_console.png`, `fader_cap_shadow.png`, `glow_radial_{amber,cyan,red}.png`, `glow_slot_{amber,cyan,red}.png`, `knob_cast_shadow.png`, `knob_metal_base.png`, `knob_metal_cap.png`, `knob_pointer.png`, `panel_shadow_9slice.png`, `screw_hex_dark.png`） | コンソール筐体 UI テクスチャ、影、発光スプライト | Desk32 用に制作された自作 UI アセット（`MIT License`） | Qt リソースとして埋め込み |
| `resources/shaders/panel_surface.frag` | ハードウェア表面質感・SDF インナーシャドウ用 GLSL シェーダソース | Desk32 オリジナルソースコード（`MIT License`）。コンパイル済み `.qsb` はビルド時に `qsb` で生成し、Git には含めない | `CMakeLists.txt` |

---

## 3. 配布形態との整合性確認 (Distribution Compliance)

1. **ソースコード配布原則:**
   - Desk32プロジェクト自身はバイナリ配布・パッケージングを行わず、ソースコードのみを公開します。
   - ユーザーは各ディストリビューションの公式パッケージマネージャを介して依存ライブラリを導入し、各自のローカル環境でビルドします。
2. **動的リンクによるLGPL遵守:**
   - LGPLライセンス（Qt 6、PipeWire、JACK、ALSA、FFmpeg、libsoxr、TagLib）のライブラリはすべて共有ライブラリ（`.so`）として動的にリンクされ、Desk32のMITライセンス下のコードベースと明確に分離されます。
   - ユーザーは任意の互換バージョンの共有ライブラリに差し替えてDesk32を実行することが可能です。
3. **第三者コードの同梱禁止 (No Vendoring):**
   - リポジトリ内にはDesk32独自のオリジナルコードおよびプロジェクト固有のアセットのみを配置し、第三者ソースコードのベンダリングや再配布を行いません。
