# BitEmulator

<p align="center">
  <img src="manual-build/icon-master-512.png" width="120" alt="BitNES icon">
  <img src="manual-build/icon-pro-512.png" width="120" alt="BitNES Pro icon">
</p>

This repository contains the source code for the **BitEmulator** series of
Android emulators published by **KasuFugu Family**. Each app in the series is
an independent **fork of one of Robert Broglia's
[.emu emulators](https://github.com/Rakashazi/emu-ex-plus-alpha)**, built on
the Imagine platform library and the EmuFramework application framework.

- [日本語版は下部にあります](#bitemulator日本語)

## The apps

| App | System | Fork of | Emulation core | Google Play packages |
|---|---|---|---|---|
| **BitNES** / BitNES Pro | NES / Famicom | NES.emu | FCEUX | `app.bitnes.android` / `app.bitnespro.android` |
| **BitGBC** / BitGBC Pro | Game Boy / Game Boy Color | GBC.emu | Gambatte | `app.bitgbc.android` / `app.bitgbcpro.android` |
| **BitGBA** / BitGBA Pro | Game Boy Advance | GBA.emu | VBA-M | `app.bitgba.android` / `app.bitgbapro.android` |

This repository holds the complete source code corresponding to those apps,
as required by their license. The upstream project is a monorepo, so the tree
also contains the other `.emu` systems unchanged and unmodified; the forks'
changes are limited to `NES.emu`, `GBC.emu`, `GBA.emu`, and one shared
EmuFramework menu change described below.

## Get the apps

- **BitNES** (free) — [Google Play](https://play.google.com/store/apps/details?id=app.bitnes.android)
- **BitNES Pro** — [Google Play](https://play.google.com/store/apps/details?id=app.bitnespro.android) (¥410 / $3.99)
- **BitGBC** (free) — [Google Play](https://play.google.com/store/apps/details?id=app.bitgbc.android)
- **BitGBC Pro** — [Google Play](https://play.google.com/store/apps/details?id=app.bitgbcpro.android) (¥410 / $3.99)
- **BitGBA** (free) — [Google Play](https://play.google.com/store/apps/details?id=app.bitgba.android)
- **BitGBA Pro** — [Google Play](https://play.google.com/store/apps/details?id=app.bitgbapro.android) (¥410 / .99)
- **BitPCE** (PC Engine / TurboGrafx-16) — in development.

## Features

- The free apps are **completely free**: no ads, no in-app purchases, and
  the full feature set of the upstream apps — save states, fast-forward,
  cheat codes, and external gamepad support included. Nothing is locked
  or removed.
- The **Pro** apps are supporter editions. Their features are **identical**
  to the free apps; the only difference is the champagne-gold icon.
  Buying Pro (¥410 / $3.99) is a way to support development.
- No games or ROMs are included in any of the apps (see
  [No games included](#no-games-included) below).

## License

The source code is free and open-source software licensed under the **GNU
General Public License v3.0 (GPLv3)**. See `LICENSE` (also preserved as
`COPYING.GPL`). The emulation cores are licensed under the GNU GPL (FCEUX:
v2 or later; Gambatte and VBA-M: GPL). All upstream copyright notices and
license texts in this tree are preserved unchanged.

## Name and icon rights

The GPL above covers the source code only. The names **"BitEmulator"**,
**"BitNES"**, **"BitGBC"**, and **"BitGBA"** (including the "Pro" variants)
and the series' icon designs are the branding of **KasuFugu Family**, and the
rights to them belong to KasuFugu Family. The GPL does not grant any right to
use these names or icons as your own branding: if you fork or redistribute
this code, you must change the name and icon to your own — just as the Bit
apps themselves changed the name and icon from the upstream `.emu` apps. See
[`NOTICE.md`](NOTICE.md) for details.

## Credits

- **Robert Broglia** — author of NES.emu, GBC.emu, GBA.emu, the Imagine
  library, and EmuFramework. Upstream project:
  <https://github.com/Rakashazi/emu-ex-plus-alpha> / <https://www.explusalpha.com>
- **The FCEUX Team** — authors of the FCEUX core. <https://fceux.com>
- **The Gambatte authors** — authors of the Gambatte core.
- **The VBA-M team** — authors of the VBA-M core.

The BitEmulator series is not affiliated with, endorsed by, or connected to
Nintendo. NES, Famicom, Game Boy, Game Boy Color, and Game Boy Advance are
trademarks of Nintendo.

## Changes from upstream

The forks' changes are intentionally minimal, and the same pattern is applied
to each app:

1. **Name and package ID** — each app carries its Bit name and its own
   package ID (see the table above; e.g. `NES.emu/metadata/conf.mk`:
   `metadata_name = BitNES`, `metadata_id = app.bitnes.android`), so it can
   be installed alongside the original `.emu` apps.
2. **Original icons** — the launcher icons, adaptive icons, and TV banners
   in each app's `res/icons/` were replaced with an original series design
   (a gamepad cross and buttons in per-system colours on a cream background;
   the Pro variants use a champagne-gold background). The BitNES master
   artwork and generator scripts are in `manual-build/`.
3. **Menu** — the "Online Documentation" item that linked to the upstream
   author's website was removed from the main menu
   (`EmuFramework/src/gui/MainMenuView.cc`, shared by all apps).
4. **Build method** — the distributed binaries were assembled with a
   Gradle-free manual pipeline (the build sandbox used for the releases
   blocked the Gradle daemon's network sockets; the pipeline reproduces the
   official build steps with CMake, javac, d8, aapt2, zipalign, and
   apksigner). See [`manual-build/BUILDING-MANUAL.md`](manual-build/BUILDING-MANUAL.md).

Everything else — emulation behavior, UI, features, and the in-app
About/Credits notices — is unchanged from upstream. The upstream project's
own README is preserved as `README-upstream.md`.

## Building

### Official upstream method

See `imagine/doc/INSTALL-Android` and the EmuFramework documentation in this
tree. In short: the framework's build scripts generate an Android project
under each `<system>.emu/build/android/`, which is then built with the
Gradle wrapper and the Android NDK.

### Manual method (used for the Play release binaries)

See [`manual-build/BUILDING-MANUAL.md`](manual-build/BUILDING-MANUAL.md) and
the scripts in `manual-build/`. Requirements: JDK 21, Android SDK
(platform 36, build-tools 36.0.0), Android NDK, CMake.

## No games included

The Bit apps contain no games, ROM files, or console BIOS files. Users
supply their own game files. (BitGBA's HLE BIOS implementation is part of
the VBA-M core; no original BIOS file is included.)

---

# BitEmulator（日本語）

<p align="center">
  <img src="manual-build/icon-master-512.png" width="120" alt="BitNES icon">
  <img src="manual-build/icon-pro-512.png" width="120" alt="BitNES Pro icon">
</p>

このリポジトリは、**KasuFugu Family** が公開しているAndroid向け
エミュレータのシリーズ **BitEmulator** のソースコードです。シリーズの
各アプリは、**Robert Broglia氏の [.emu エミュレータ](https://github.com/Rakashazi/emu-ex-plus-alpha)
の独立したフォーク**であり、Imagineプラットフォームライブラリと
EmuFrameworkアプリケーションフレームワークを基盤としています。

## アプリ一覧

| アプリ | 機種 | フォーク元 | エミュレーションコア | Google Play パッケージ |
|---|---|---|---|---|
| **BitNES** / BitNES Pro | NES / ファミコン | NES.emu | FCEUX | `app.bitnes.android` / `app.bitnespro.android` |
| **BitGBC** / BitGBC Pro | ゲームボーイ / ゲームボーイカラー | GBC.emu | Gambatte | `app.bitgbc.android` / `app.bitgbcpro.android` |
| **BitGBA** / BitGBA Pro | ゲームボーイアドバンス | GBA.emu | VBA-M | `app.bitgba.android` / `app.bitgbapro.android` |

このリポジトリは、上記アプリに対応する完全なソースコードを、ライセンスの
要求に基づき公開するものです。上流プロジェクトがモノレポのため、ツリーには
他の `.emu` システムも無変更のまま含まれています。フォーク側の変更は
`NES.emu`、`GBC.emu`、`GBA.emu` と、後述するEmuFrameworkのメニューの
共通変更のみです。

## Google Play で入手

- **BitNES**（無料） — [Google Play](https://play.google.com/store/apps/details?id=app.bitnes.android)
- **BitNES Pro** — [Google Play](https://play.google.com/store/apps/details?id=app.bitnespro.android)（¥410 / $3.99）
- **BitGBC**（無料） — [Google Play](https://play.google.com/store/apps/details?id=app.bitgbc.android)
- **BitGBC Pro** — [Google Play](https://play.google.com/store/apps/details?id=app.bitgbcpro.android)（¥410 / $3.99）
- **BitGBA**（無料） — [Google Play](https://play.google.com/store/apps/details?id=app.bitgba.android)
- **BitGBA Pro** — [Google Play](https://play.google.com/store/apps/details?id=app.bitgbapro.android)（¥410 / .99）
- **BitPCE**（PCエンジン） — 開発中です。

## 特徴

- 無料版は**完全無料**です。広告なし、アプリ内課金なしで、上流アプリの
  全機能（ステートセーブ、早送り、チートコード、外部ゲームパッド対応）
  をそのまま使えます。機能制限はありません。
- **Pro** 版は応援版です。機能は無料版と**まったく同じ**で、違いは
  アイコンがシャンパンゴールドになることだけです（¥410 / $3.99）。
- どのアプリにもゲームやROMは同梱されていません（下記の
  「ゲームは同梱されていません」を参照）。

## ライセンス

ソースコードは **GNU General Public License v3.0（GPLv3）** で
ライセンスされたフリーでオープンソースのソフトウェアです。全文は
`LICENSE`（`COPYING.GPL` としても保持）をご覧ください。エミュレーション
コアはGNU GPLでライセンスされています（FCEUXはv2以降、GambatteとVBA-Mは
GPL）。このツリー内の上流の著作権表示とライセンス文はすべて変更なく
保持されています。

## 名称とアイコンの権利

上記のGPLが対象とするのはソースコードのみです。**「BitEmulator」**、
**「BitNES」**、**「BitGBC」**、**「BitGBA」**の名称（「Pro」バージョンを
含む）と、シリーズのアイコンデザインは、発行者である **KasuFugu Family**
のブランディングであり、その権利は KasuFugu Family に帰属します。GPLは
名称やアイコンを自分のブランドとして使う権利までは許諾しません。この
コードをフォークまたは再配布する場合は、名称とアイコンを自前のものに
変更してください。これはBitシリーズ自身が上流の `.emu` アプリから名称と
アイコンを変更したのと同じ関係です。詳細は [`NOTICE.md`](NOTICE.md) を
ご覧ください。

## クレジット

- **Robert Broglia** — NES.emu、GBC.emu、GBA.emu、Imagineライブラリ、
  EmuFrameworkの作者。上流プロジェクト:
  <https://github.com/Rakashazi/emu-ex-plus-alpha> / <https://www.explusalpha.com>
- **FCEUX Team** — FCEUXコアの作者。 <https://fceux.com>
- **Gambatteの作者ら** — Gambatteコアの作者。
- **VBA-Mチーム** — VBA-Mコアの作者。

BitEmulatorシリーズは任天堂とは提携しておらず、任天堂による承認・推奨を
受けたものではありません。NES、ファミコン、ゲームボーイ、ゲームボーイ
カラー、ゲームボーイアドバンスは任天堂の商標です。

## 上流からの変更点

フォークの変更は意図的に最小限にし、各アプリに同じパターンを適用しています：

1. **名称とパッケージID** — 各アプリにBitシリーズの名称と専用の
   パッケージIDを設定（一覧表参照。例：`NES.emu/metadata/conf.mk` の
   `metadata_name = BitNES`、`metadata_id = app.bitnes.android`）。
   本家の `.emu` アプリと併存インストールできます。
2. **オリジナルのアイコン** — 各アプリの `res/icons/` のランチャーアイコン、
   アダプティブアイコン、TVバナーを、シリーズ共通のオリジナルデザイン
   （クリーム地に機種ごとの色の十字キーとボタン。Pro版は地のみ
   シャンパンゴールド）に差し替え。BitNESのマスター画像と生成スクリプトは
   `manual-build/` にあります。
3. **メニュー** — 上流作者のWebサイトへリンクしていた「Online Documentation」
   項目をメインメニューから削除（`EmuFramework/src/gui/MainMenuView.cc`、
   全アプリ共通）。
4. **ビルド方法** — 配布バイナリはGradleを使わない手動パイプラインで
   組み立てました（リリースに使ったビルド環境ではGradleデーモンのソケット
   通信が遮断されていたため。公式ビルドの手順をCMake、javac、d8、aapt2、
   zipalign、apksignerで再現したものです）。
   [`manual-build/BUILDING-MANUAL.md`](manual-build/BUILDING-MANUAL.md) 参照。

エミュレーションの動作、UI、機能、アプリ内のAbout/クレジット表示は
上流から変更していません。上流プロジェクト自体のREADMEは
`README-upstream.md` として保持しています。

## ビルド方法

### 公式の方法

このツリー内の `imagine/doc/INSTALL-Android` とEmuFrameworkのドキュメントを
参照してください。概要：フレームワークのビルドスクリプトが各
`<system>.emu/build/android/` にAndroidプロジェクトを生成し、Gradle
ラッパーとAndroid NDKでビルドします。

### 手動の方法（Play配布バイナリで使用）

`manual-build/BUILDING-MANUAL.md` と `manual-build/` 内のスクリプトを
参照してください。必要なもの：JDK 21、Android SDK（プラットフォーム36、
build-tools 36.0.0）、Android NDK、CMake。

## ゲームは同梱されていません

Bitシリーズのアプリにゲーム、ROMファイル、実機BIOSファイルは含まれて
いません。ゲームファイルは利用者自身が用意するものです（BitGBAのHLE
BIOS実装はVBA-Mコアの一部であり、実機BIOSファイルは同梱していません）。
