# Desk32

[English](README.md) | [日本語]

**Desk32** は、最高品質のモニタリング環境をローカルに再現する、オーディオマニア向けスタジオコンソール型ミュージックプレーヤー（Linux専用）です。

> **注意:** Desk32 は純粋な音質評価・リファレンス試聴のためのスタジオコンソールであり、DJ用同時ミキシング機能、ビート同期、クロスフェーダー等は明確に除外しています。

---

## 主要な特徴

- **Reference Deck System:** メイン画面に 4Deck（Deck A〜D）を常時表示。独立した Transport・Seek 位置を保持し、ワンタッチ比較試聴を実現。「通常切り替え（位置保持）」と「比較切り替え（切替元Pause＋切替先へサンプル/ms単位シーク＋Deck別オフセット調整）」の2モード制。
- **フォルダ連続試聴（Folder Session）:** フォルダ直下の音源を自然順スナップショットで先頭から再生。肥大化したPlaylist機能に頼らず、アルバムやフォルダごとの順次試聴を補助。
- **3系統のOutput Path（段階的実装）:**
  1. *Listening Path*: リスニング専用補正（ヘッドホン/スピーカー/部屋音響補正）。
  2. *Render Monitor Path*: リスニング補正混入なしでマスタリング結果そのものを試聴。
  3. *Render / File Output Path*: オフラインファイルレンダリング経路（Phase 4）。
- **内部処理 64-bit float 基準:** 内部ミキサー・サミング・内蔵DSPの基本演算は IEEE 754 64-bit 倍精度浮動小数点（double precision）を採用。
- **スタジオコンソール型UI:** WQHD (2560 × 1440) フルスクリーンを標準ターゲットとし、トラック波形表示必須、32-band GEQおよび左右各12バンドPEQの非破壊全面切り替えを搭載。
- **完全ローカル完結:** ネットワーク通信、テレメトリ、クラウド同期、オンラインAI機能を一切排除。ジャケット画像（Artwork）の抽出・キャッシュも行わない完全プライバシー設計。
- **非同期操作ログ（Log Tab）:** SQLiteへの非同期構造化記録およびJSONLエクスポート。Audio Threadを一切ブロックしない設計。

---

## 技術スタックとビルド要件

- **開発言語:** C++20
- **GUIフレームワーク:** Qt 6（≥ 6.8、`Core` / `Gui` / `Qml` / `Quick` / `QuickControls2` / `LinguistTools` / `Sql`、テスト用に `Test`）
- **メタデータライブラリ:** TagLib（≥ 2.0、CMake の `pkg-config` で構成時に下限検証）
- **音声バックエンド・DSP:** PipeWire（`libpipewire-0.3`）/ JACK（`jack`）/ ALSA（`alsa-lib`）/ libsoxr（`soxr`）/ FFmpeg（`libavcodec`, `libavformat`, `libavutil`, `libswresample`）
- **ストレージ・描画:** SQLite 3、Vulkan（headers + ICD loader）、OpenGL フォールバック
- **ビルドシステム:** CMake (≥ 3.22) & Ninja
- **対象プラットフォーム:** Linux デスクトップ (X11 / Wayland)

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
  - 上記の実機検証環境以外の環境（CI 検証環境およびその他の Linux 環境）については、**ビルドおよび単体テスト（CTest）の通過までが検証範囲**であり、**音声経路（PipeWire 実グラフ・実機 DAC 出力・192 kHz 実駆動等）は未検証**です。

---

## ソースコードからのビルド

Desk32 はソースコード公開のみで配布されます。依存ライブラリは各自のディストリビューションのパッケージマネージャから導入してください（**Qt 6.8 以上**・**TagLib 2.0 以上**・**CMake 3.22 以上**が必須です）。

### 前提パッケージの導入 (Arch Linux / CachyOS)

```bash
sudo pacman -S --needed base-devel cmake ninja pkgconf qt6-base qt6-declarative qt6-tools qt6-shadertools \
    pipewire jack2 alsa-lib sqlite flac libvorbis opus ffmpeg libsoxr taglib vulkan-headers vulkan-icd-loader
```

### 参考パッケージ構成 (Ubuntu 26.04+ / Fedora 44+)

- **Ubuntu（26.04 以降 / TagLib ≥ 2.0）:** `build-essential cmake ninja-build pkg-config qt6-base-dev qt6-declarative-dev qt6-tools-dev qt6-l10n-tools qt6-shader-baker qt6-shadertools-dev libgl1-mesa-dev libasound2-dev pipewire libpipewire-0.3-dev libjack-jackd2-dev libsoxr-dev libsqlite3-dev libavcodec-dev libavformat-dev libavutil-dev libswresample-dev libtag1-dev ffmpeg`
- **Fedora（44 以降 / TagLib ≥ 2.0）:** `gcc-c++ cmake ninja-build pkgconf-pkg-config qt6-qtbase-devel qt6-qtdeclarative-devel qt6-qttools-devel qt6-qtshadertools-devel mesa-libGL-devel alsa-lib-devel pipewire pipewire-devel pipewire-jack-audio-connection-kit-devel soxr-devel sqlite-devel ffmpeg-free ffmpeg-free-devel taglib-devel vulkan-headers vulkan-loader-devel`

> **補足:** メタデータの読み書き・検証には **TagLib 2.0 以上** と `pkgconf` / `pkg-config`（CMake 構成時の `taglib` 検出に必須）が必要です。TagLib 1.x 系では CMake の configure 段階でエラーになります。

### ビルドとテストの実行

```bash
# CMake Preset を使用した構成 (GCC & Ninja デバッグ)
cmake --preset default

# ビルド実行
cmake --build --preset default

# 単体テストの自動実行
ctest --preset default
```

Clang コンパイラでビルドする場合:

```bash
cmake --preset clang-debug
cmake --build --preset clang-debug
ctest --preset clang-debug
```

---

## 既知の問題

### ウィンドウを表示したまま再生を続けるとメモリ使用量が増え続けます

Desk32 を Wayland 環境で使い、ウィンドウを表示したまま再生を続けると、
プロセスのメモリ使用量（RSS）が時間に対してほぼ線形に増加します。
開発環境での実測では、12時間の連続再生で **+54.8 MB/h**（335.9 MB → 974.3 MB）
でした。プロセス自体は安定して動作し続け、再生や音声への影響（XRUN）は
同条件で確認されていません。ウィンドウを最小化すると増加は止まります。

#### 原因

Desk32 本体のコードではなく、描画プラットフォーム側の不具合です。
調査の結果、増加分の主因（約 +49.3 MB/h）は、画面のフレーム描画のたびに
Qt Wayland の EGL 統合が発行する `wl_display.sync` の応答イベントが、
libwayland-client の内部で1件あたり216バイトのまま滞留し続けることでした
（フレームレート約63.4回/秒 × 216バイト）。このイベントキューの処理は
アプリケーション側からは操作できず、Desk32 のコードでは根本的に
修正できません。対象キューのハンドルがアプリに公開されていないためです。

#### 調査の経緯（要約）

1. 9.8時間および12時間の長時間再生テストで、約 +54〜55 MB/h の線形増加を再現。
   増加は曲の切り替えとは無相関で、スレッド数・ファイルディスクリプタ数は安定。
2. 短時間の条件切り分けで、最小化したアイドル状態では増加しないこと、
   DSP チェーンを全バイパスしても増加が変わらないことを確認し、
   原因を「表示を伴う描画」側に絞り込み。
3. heaptrack によるヒープ計測で、増加の94%が libwayland-client の
   `wl_display_read_events` 内部の単一の確保サイト（216バイト、フレームと
   同じ頻度で確保され、終了時まで解放されない）であることを特定。
   Desk32 自身のコードはこの経路に現れないことを、スタックトレースでも確認。
4. `WAYLAND_DEBUG=client` のプロトコルログで、フレームあたりのイベントを
   実数で数え、上記の sync コールバックが 63.42回/秒で届くこと、その量が
   メモリ増加量と一致することを確認。

#### 影響と回避策

- 影響は「表示したまま再生を続けた時間」に比例します（実測環境で約 +49 MB/h が
  本件分）。長時間再生しない使い方や、最小化して聴く使い方では問題になりません。
- XWayland（`QT_QPA_PLATFORM=xcb`）での起動では発生しません
  （2026-11-14 実測：30分再生でメモリ増加はほぼゼロ。Wayland 経路が
  発生の必要条件であることを確認しました）。
- 描画バックエンドを Vulkan に切り替えた場合も発生しません
  （2026-11-14 実測：同条件でほぼゼロ。問題が EGL の描画経路にあることの
  裏付けです）。
- **現在の構成（2026-11-16 決定、2026-11-17 実装）**：Desk32 の既定バックエンドは Vulkan です
  （この問題は発生しません）。Vulkan が使えない環境では OpenGL に
  フォールバックしますが、その場合は特に NVIDIA＋Wayland の組み合わせで
  本件が発生しうるため、長時間再生ではご注意ください。OpenGL での利用時は
  上記の xcb 起動も回避策になります。
- Qt またはグラフィックスドライバ（EGL）側の修正で解消する可能性があり、
  依存ライブラリの更新時には再確認します。

#### 確認した環境

- OS：CachyOS、デスクトップ環境：COSMIC（Wayland）、GPU：NVIDIA（EGL）
- Desk32 ビルド：コミット `94960aa`（2026-11-12）
- 他の環境（異なるコンポジタ、GPU、Qt の版）では、発生の有無や増加量が
  異なる可能性があります。

---

## ライセンス

- Desk32 の自作コードは [MIT License](LICENSE) のもとで公開されています。
- 第三者ライブラリのライセンスおよび配布条件の詳細は [THIRD-PARTY-LICENSES.ja.md](THIRD-PARTY-LICENSES.ja.md) を参照してください。

