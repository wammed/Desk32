<p align="center">
  <img src="images/Desk32-Banner.jpeg" alt="Desk32">
</p>

# Desk32

[English](README.md) | [日本語]

**Desk32** は Linux 向けのスタジオコンソール型ミュージックプレーヤーです。4つのリファレンスデッキでの音源比較、内蔵 DSP チェーンでの処理、その結果のファイルへの書き出しを、すべてローカルで完結して行うために作られています。ネットワーク通信やテレメトリはありません。

Desk32 は DJ ツールではありません。ビートシンク、クロスフェーダー、ライブラリデータベースはありません。

![Desk32 メインコンソール — GEQ](images/screenshot-geq.png)

![Desk32 メインコンソール — PEQ](images/screenshot-peq.png)

## デモ動画

動画内の音声はすべて FFmpeg で生成した合成デモ音源です
（docs/gen_5_demos.fish 参照）。第三者の録音物は使っていません。
Deck切り替えとフォルダセッション — 4つの Reference Deck 間の通常／比較切り替えと、
フォルダ連続再生。
https://github.com/user-attachments/assets/bd253613-c147-4b16-a08c-4a6cd646e049
External Insert — 外部 LV2 ホスト（Carla + LSP Flanger Stereo）経由のルーティングと
レイテンシ較正。
https://github.com/user-attachments/assets/eb8fc842-77c5-46c9-9368-6bb23e0e63cc
DSP・プリセット・Render — プリセット選択、PEQ編集、オフラインRender、
Global Bypass での比較。
https://github.com/user-attachments/assets/b01b20b8-4733-4af4-8cef-87a0943925e4

---

## 主要な特徴

- **リファレンスデッキ:** 常時表示の4デッキ（A–D）。各デッキが独立したトランスポート、シーク位置、ロックを持ちます。デッキ間の即時切り替えと、比較のために再生位置へジャンプする切り替え（シーク着地はミリ秒精度）ができます。
- **フォルダセッション:** フォルダを自然順に先頭から通して聴きます。プレイリストもライブラリデータベースも使いません。
- **内蔵 DSP チェーン:** 32バンド GEQ、パラメトリック EQ（左右独立・各16バンド）、ハイパス／ローパスフィルター、コンプレッサー、リミッター、リバーブ。すべて 64-bit float 処理で、DSP 別プリセットと Global プリセットを持ちます。
- **External Insert:** PipeWire/JACK 経由で外部プラグインホスト（Carla など）をチェーンに挿入できます。レイテンシー較正つき。
- **3つの出力経路:** Listening（リスニング補正 EQ つき）、Render Monitor（補正なしで書き出し結果をモニター）、ファイルへの Render（WAV、FLAC、ALAC、WavPack。失敗・キャンセル時は完全ロールバック）。
- **ワークスペース:** 作業コピーは専用フォルダの中だけに置きます。外のファイルは変更しません。
- **ローカル完結とログ:** ネットワーク通信なし、テレメトリなし、アートワークは抽出も表示もしません。全操作はローカルの SQLite ログに記録され（JSONL エクスポート可）、記録はオーディオスレッドの外で行います。

## 対応形式

- **再生:** FLAC、WAV/PCM、AIFF、MP3、Ogg Vorbis、Opus、ALAC（`.m4a`）、WavPack。全経路（デッキへのロード、フォルダセッション、ワークスペース取り込み、Render 入力）で対応します。
- **非対応:** AAC（`.m4a` 内の AAC を含む）、WMA、DSD（`.dsf` / `.dff`）はコーデック単位で排除され、理由が画面に表示されログに記録されます。`.m4a` 内の ALAC は対応します。
- **Render 書き出し:** WAV、FLAC、ALAC、WavPack。

---

## クイックスタート

Desk32 はソースコードのみで配布されます。まずソースを取得します：

```bash
git clone https://github.com/wammed/Desk32.git
cd Desk32
```

そこから先は、インストールスクリプトが最短の導入方法です：

| ディストリビューション | コマンド |
|---|---|
| CachyOS + COSMIC | `./scripts/install-cachyos-cosmic.sh` |
| Arch Linux | `./scripts/install-arch.sh` |
| Ubuntu 26.04+ | `./scripts/install-ubuntu.sh` |
| Fedora 44+ | `./scripts/install-fedora.sh` |

各スクリプトは、ディストリビューションのパッケージマネージャで依存関係の確認と導入を行うため、**root 権限（sudo）の入力が必要**です。その後 CMake + Ninja（Release）でビルドし、`~/.local`（バイナリ、デスクトップランチャー、アイコン）へインストールします。インストール後は、アプリケーションランチャーまたは `desk32` コマンドで起動できます。

便利なオプション（全スクリプト共通）：`--system` は `~/.local` の代わりに `/usr/local` へ**システム全体にインストール**します。`--skip-deps` は依存関係の導入をスキップ、`--with-tests` はビルド後にテストスイートを実行、`--uninstall` はスクリプトが入れたものをすべて削除します。

CachyOS スクリプトは基準環境で検証済みです（下記）。Ubuntu／Fedora スクリプトはベストエフォートです。

### 手動ビルド

要件：**Qt ≥ 6.8**、**TagLib ≥ 2.0**（CMake の構成時に強制）、**CMake ≥ 3.22**、Ninja、および「技術スタック」に挙げたライブラリ。

#### 前提パッケージの導入（Arch Linux / CachyOS）

```bash
sudo pacman -S --needed base-devel cmake ninja pkgconf qt6-base qt6-declarative qt6-tools qt6-shadertools \
    pipewire jack2 alsa-lib sqlite flac libvorbis opus ffmpeg libsoxr taglib vulkan-headers vulkan-icd-loader
```

#### 前提パッケージ（Ubuntu 26.04+ / Fedora 44+）

- **Ubuntu（26.04 以降 / TagLib ≥ 2.0）:** `build-essential cmake ninja-build pkg-config qt6-base-dev qt6-declarative-dev qt6-tools-dev qt6-l10n-tools qt6-shader-baker qt6-shadertools-dev libgl1-mesa-dev libasound2-dev pipewire libpipewire-0.3-dev libjack-jackd2-dev libsoxr-dev libsqlite3-dev libavcodec-dev libavformat-dev libavutil-dev libswresample-dev libtag1-dev ffmpeg`
- **Fedora（44 以降 / TagLib ≥ 2.0）:** `gcc-c++ cmake ninja-build pkgconf-pkg-config qt6-qtbase-devel qt6-qtdeclarative-devel qt6-qttools-devel qt6-qtshadertools-devel mesa-libGL-devel alsa-lib-devel pipewire pipewire-devel pipewire-jack-audio-connection-kit-devel soxr-devel sqlite-devel ffmpeg-free ffmpeg-free-devel taglib-devel vulkan-headers vulkan-loader-devel`

> **補足:** メタデータの読み書き・検証には **TagLib 2.0 以上** と `pkgconf` / `pkg-config`（CMake 構成時の `taglib` 検出に必須）が必要です。TagLib 1.x 系では CMake の configure 段階でエラーになります。

```bash
cmake --preset default
cmake --build --preset default
ctest --preset default
```

Clang でビルドする場合：

```bash
cmake --preset clang-debug
cmake --build --preset clang-debug
ctest --preset clang-debug
```

---

## 技術スタック

- **言語／UI:** C++20、Qt 6（≥ 6.8、Core、Gui、Qml、Quick、QuickControls2、Sql）、Vulkan レンダリング（OpenGL フォールバックあり）
- **音声:** PipeWire（`libpipewire-0.3`）。JACK は PipeWire-JACK 互換レイヤー経由（ALSA ネイティブバックエンドは未実装・将来拡張）
- **デコード／変換:** FFmpeg（`libavcodec`、`libavformat`、`libavutil`、`libswresample`）。リサンプリングは libsoxr
- **メタデータ:** TagLib（≥ 2.0）
- **保存:** SQLite 3（操作ログ、Qt Sql 経由）
- **ビルド:** CMake（≥ 3.22）& Ninja

---

## 検証済み環境と検証範囲

- **実機検証環境（基準環境）:**
  - OS / DE: **CachyOS + COSMIC Desktop Environment（Wayland）**
  - 音声駆動: **PipeWire 192 kHz 駆動**、**Steinberg UR22**（USB Audio）
- **CI 検証環境（ビルド＋CTest 通過）:**
  - **Ubuntu（`ubuntu-latest`）** — Release / Debug / ASan+LSan / UBSan / TSan
  - **Fedora（`fedora:latest` コンテナ）** — Release ビルド＋CTest
  - **Arch Linux（`archlinux:latest` コンテナ）** — Release ビルド＋CTest
  *（各環境の具体的な OS・Qt・TagLib・FFmpeg バージョンは GitHub Actions CI のジョブログに出力されます。）*
- **他環境における検証範囲の明記:**
  - 上記の実機検証環境以外の環境（CI 検証環境およびその他の Linux 環境）については、**ビルドおよび単体テスト（CTest）の通過までが検証範囲**であり、**音声経路（PipeWire 実グラフ・実機 DAC 出力・サンプルレート切り替え等）は未検証**です。

---

### 注意：PipeWire のサンプルレートと量子について

Desk32 は、再生および External Insert のストリームを設定したサンプルレート（最大 192 kHz）で開き、オーディオグラフがそれに追従することを想定しています。ただし PipeWire の既定設定では、次の理由で想定どおりにならない環境があります。

- PipeWire の既定ではグラフのレートが 48 kHz に制限されています（`default.clock.allowed-rates = [ 48000 ]`）。この場合、192 kHz のストリームは PipeWire 内部で 4:1 リサンプリングされ、ハードウェアは 48 kHz のまま動作します（Direct Mode が実態どおりになりません）。
- 他のクライアントがグラフの量子（周期サイズ）を引き上げることもあります。大きなレイテンシを要求するブラウザや、`node.lock-quantum = true` で動作する JACK ホストは、グラフを大きな量子に固定し、Desk32 側からは下げられません。

DAC がハイレート対応でネイティブ駆動したい場合は、`~/.config/pipewire/pipewire.conf.d/10-desk32-192k.conf` のようなドロップインを置いて許可レートを広げてください：

```
context.properties = {
    default.clock.rate          = 192000
    default.clock.allowed-rates = [ 44100 48000 88200 96000 176400 192000 ]
    default.clock.quantum       = 1024
    default.clock.max-quantum   = 2048
}
```

反映にはユーザーサービスの再起動（`systemctl --user restart pipewire pipewire-pulse wireplumber`）が必要で、実レートと量子は `pw-top` で確認できます。

- `allowed-rates` は許可リストであり強制ではありません。対応しないレートにデバイスが切り替わることはなく、デバイスごとにクロックは独立しているため、他の出力（HDMI、Bluetooth 等）には影響しません。
- ネイティブ駆動でも量子が大きな値に固定されることはあります。Desk32 の Insert 経路は大きな量子でも動作しますが、External Insert の挙動がおかしい場合は、まず `pw-top` で実レートと量子を確認してください。

---

## 既知の問題

- **OpenGL フォールバック経路でのメモリ増加（Wayland）:** Wayland で OpenGL レンダリングバックエンドにフォールバックした場合、ウィンドウを表示したまま再生を続けるとメモリ使用量（RSS）がほぼ線形に増加します（基準環境の実測で +54.8 MB/h）。原因は Qt Wayland の EGL 統合側にあり、Desk32 のコードにはなく、再生自体への影響はありません。既定の Vulkan バックエンドでは発生しません。詳細・調査記録・回避策：[docs/KNOWN_ISSUES.ja.md](docs/KNOWN_ISSUES.ja.md)

---

## ドキュメント

- [機能一覧](docs/FEATURES.ja.md) — 実装済み機能の一覧
- [操作マニュアル](docs/MANUAL.ja.md) — 主要操作（ワークスペース／Render／プリセット／Safe Exit／Log Tab）の説明
- [サードパーティライセンス](THIRD-PARTY-LICENSES.ja.md) — 全依存ライブラリと同梱素材のライセンス台帳
- [IP コンプライアンス](docs/IP_COMPLIANCE.ja.md) — ロゴ・アイコン素材の出所と条件
- [既知の問題 — 詳細](docs/KNOWN_ISSUES.ja.md) — 上記の要約のもとになった調査記録

---

## 開発について

Desk32 は、AI（Google Gemini、Meta Muse、OpenAI ChatGPT）と相談しながら設計・実装・検証を重ねた、いわゆる "vibe coding" による個人の趣味プロジェクトです。仕様の検討、コードの作成とレビュー、テスト結果の分析を AI と共同で進め、最終的な決定と実機での検証は作者自身が行っています。

興味のある方向けに、開発履歴・Phase 6 検証記録・完成条件対応表を [`docs/dev/`](docs/dev/) に置いています。

---

## ライセンス

Desk32 自体のコードは [MIT ライセンス](LICENSE.ja.md) で公開されています。サードパーティライブラリと同梱素材のライセンスは [THIRD-PARTY-LICENSES.ja.md](THIRD-PARTY-LICENSES.ja.md) に記載しています。Desk32 はサードパーティライブラリを動的リンクし、そのソースコードは同梱していません。
