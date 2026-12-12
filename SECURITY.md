# Security Policy / セキュリティポリシー

[English](#english) | [日本語](#japanese)

> Desk32 is an **offline-only** Linux audio console with zero network connections and zero AI features, distributed as source code only. See [docs/SPECIFICATION.md](docs/SPECIFICATION.md) and [THIRD-PARTY-LICENSES.md](THIRD-PARTY-LICENSES.md) for architecture and dependency details.

---

<a id="english"></a>
## English

### Supported Versions

Desk32 is an independently maintained open-source project distributed as source code only. Security fixes are provided on a best-effort basis for the latest release and the `main` branch.

| Version | Supported |
| --- | --- |
| Latest release / `main` | :white_check_mark: |
| Older releases | :x: |

### Reporting a Vulnerability

**Please do not report security vulnerabilities through public GitHub issues, discussions, or pull requests.**

Instead, please report them privately using GitHub's Private Vulnerability Reporting feature:

* **Private report form:** [Report a vulnerability](https://github.com/wammed/Desk32/security/advisories/new)
  (or go to the **Security** tab -> **Advisories** -> **Report a vulnerability**)

To help triage the issue efficiently, please include:

1. A clear description of the vulnerability and its security impact
2. Concrete, reproducible steps or a minimal proof of concept (e.g., crafted audio file, preset, or workspace layout)
3. Your environment details (Linux distribution, compiler, Qt 6 / PipeWire / FFmpeg versions, and Desk32 version / commit SHA)
4. Sanitizer output (ASan / UBSan / TSan) or stack trace, if available

### Response Expectations

Because Desk32 is maintained individually, response times are best-effort with no formal SLA, and there is currently no bug bounty program. Confirmed vulnerabilities will be coordinated and patched privately before public disclosure.

### Scope

#### In Scope
* Memory safety issues (buffer overflow, use-after-free, out-of-bounds read/write, arbitrary code execution) in Desk32's C++ codebase triggered by malformed audio files, metadata tags, DSP presets, or SQLite databases
* Workspace isolation and file-safety boundary bypasses (e.g., symlink/hardlink handling bypasses, escaping the active workspace directory, `.desk32` reserved path handling, or unintended file overwrite/deletion during Render or metadata editing)
* Privilege escalation, unsafe path handling, or unintended system modifications in the bundled install scripts

#### Out of Scope
* Vulnerabilities solely inside OS-provided dynamically linked libraries (e.g., Qt 6, FFmpeg, PipeWire, JACK, TagLib, SQLite3, libsoxr); Desk32 does not bundle third-party binaries, and those libraries are patched via your distribution's package manager
* Vulnerabilities or crashes inside external audio hosts or plugins (e.g., Carla, LV2/VST plugins) launched independently by the user
* Network, remote, or web-based attack vectors (Desk32 makes zero network connections by design)
* Non-security GUI rendering or audio hardware compatibility issues on environments outside the reference environment (CachyOS + COSMIC DE); please open a regular issue instead
* Automated scanner outputs or AI-generated reports without a verified, reproducible PoC

---

<a id="japanese"></a>
## 日本語

### サポート対象バージョン

Desk32 はソースコード公開のみの個人開発オープンソースプロジェクトです。セキュリティ修正は最新リリースおよび `main` ブランチのみを対象に、ベストエフォートで提供します。

| バージョン | サポート状況 |
| --- | --- |
| 最新リリース / `main` | :white_check_mark: |
| 過去のリリース | :x: |

### 脆弱性の報告方法

**セキュリティ上の脆弱性は、公開の GitHub Issue・Discussions・Pull Request には投稿しないでください。**

GitHub の Private Vulnerability Reporting（非公開の脆弱性報告）機能からご報告ください。

* **非公開報告フォーム:** [脆弱性を報告する](https://github.com/wammed/Desk32/security/advisories/new)
  （リポジトリ上部の **Security** タブ → **Advisories** → **Report a vulnerability** からも開けます）

円滑な確認のため、可能な範囲で以下の情報を含めてください。

1. 脆弱性の概要と想定されるセキュリティ影響
2. 再現手順または最小限の検証データ（不正な音源ファイル、プリセット、ワークスペース構成など）
3. 動作環境（Linux ディストリビューション、コンパイラ、Qt 6 / PipeWire / FFmpeg のバージョン、Desk32 のバージョンまたはコミット SHA）
4. サニタイザー出力（ASan / UBSan / TSan）やスタックトレース（取得できる場合）

### 対応方針

個人でのメンテナンスのため対応期限（SLA）の保証およびバグバウンティ制度はありませんが、報告内容は確認のうえベストエフォートで対応します。再現・影響が確認された脆弱性は、修正準備が整うまで非公開で調整し、修正後に公開します。

### 対象範囲（スコープ）

#### 対象（In Scope）
* 細工された音源ファイル・メタデータタグ・DSP プリセット・SQLite データベースの読み込みに起因する、Desk32 本体（C++ コード）のメモリ安全性脆弱性（バッファオーバーフロー、UAF、範囲外アクセス、任意コード実行など）
* ワークスペース境界およびファイル保護機構の迂回（シンボリックリンク／ハードリンク拒否の突破、ワークスペース外への脱出、`.desk32` 予約領域の不正操作、Render やタグ編集時の意図しない上書き・削除など）
* 付属インストールスクリプトにおける権限昇格、不安全なパス処理、意図しないシステム変更

#### 対象外（Out of Scope）
* OS のパッケージマネージャ経由で動的リンクされる外部ライブラリ単体の脆弱性（Qt 6、FFmpeg、PipeWire、JACK、TagLib、SQLite3、libsoxr 等）。Desk32 は第三者バイナリを同梱しないため、各ディストリビューションのセキュリティ更新で対応されます
* ユーザーが独立起動・接続する外部オーディオホストやプラグイン（Carla、LV2/VST プラグイン等）側の不具合・脆弱性
* ネットワーク通信を前提とする攻撃ベクトル（Desk32 は設計上、外部通信を一切行いません）
* 基準環境（CachyOS + COSMIC DE）以外での GUI 描画や実機オーディオ互換性に関する非セキュリティ不具合（通常の Issue でご報告ください）
* 再現可能な PoC を伴わない自動スキャナー出力や AI 生成レポート