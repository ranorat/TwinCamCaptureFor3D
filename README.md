# TwinCamCaptureFor3D

2台のカメラを用いた 3D 撮影・キャプチャを主目的とする Windows 向けデスクトップアプリケーションです。  
ネイティブのキャプチャ／エンコード処理は `CaptureBridge.dll` に分離しており、GUI 側は .NET 10 / WPF で構成されています。
中心点や罫線を利用し縦横の位置を手動で合わせ、同時に画像・動画として保存し立体視用の素材を作る支援をします。

## プロジェクト構成（Twin / Mono）

- **Twin（主目的プログラム: `TwinCamCaptureFor3D.exe`）**  
  2台構成での 3D キャプチャ・プレビュー・録画・設定操作を行う本番向け GUI です。
- **Mono（単体テスト・検証用プログラム: `TwinCamCaptureFor3D_Mono.exe`）**  
  単一系統での動作確認、パイプライン切り分け、回帰テスト向けの検証用 GUI です。
- **CaptureBridge.dll**  
  DirectShow / Media Foundation / WIC / DXGI / D3D11 / CfgMgr32 等を用いたネイティブブリッジです。

## 主な機能

- カメラ／デバイスの列挙とキャプチャセッション制御（Twin: 2系統 / Mono: 単体検証）
- カメラ設定ウィンドウによるパラメータ調整
- オーバーレイ描画・プレビュー表示
- アプリ内ライセンス表示ダイアログ（`LICENSE` および `THIRD_PARTY_NOTICES.txt` の埋め込み表示）

## 実行環境（必要なもの）

配布物（フレームワーク依存構成・`CaptureBridge.dll` 分離）を利用する場合、対象 PC に以下が必要です。

- **OS**: Windows (x64)
- **Microsoft .NET 10 Desktop Runtime (x64)**  
  ページ内の「.NET デスクトップ ランタイム 10.0.x」から **Windows / x64** のインストーラーを選択してください。  
  - 公式ダウンロード（日本語）: https://dotnet.microsoft.com/ja-jp/download/dotnet/10.0
  - 公式ダウンロード（英語）: https://dotnet.microsoft.com/en-us/download/dotnet/10.0
  - 補足: `winget` を使う場合は `winget install -e --id Microsoft.DotNet.DesktopRuntime.10` でも導入できます。
- **Microsoft Visual C++ Redistributable (x64)（最新版 v14 系）**  
  `CaptureBridge.dll` が `/MD`（動的リンク）でビルドされているため必要です。  
  - インストーラー（x64）: https://aka.ms/vc14/vc_redist.x64.exe
  - 公式ドキュメント: https://learn.microsoft.com/ja-jp/cpp/windows/latest-supported-vc-redist?view=msvc-180
- **ハードウェア**: 対応する USB カメラ／キャプチャデバイス（Twin は 2 台構成）、Intel Quick Sync Video 等の利用時は対応ドライバ／環境

## 配布ファイル構成（ZIP 展開例）

- `TwinCamCaptureFor3D.exe`（主目的・Twin 版
- `TwinCamCaptureFor3D_Mono.exe`（検証用・Mono 版。必要に応じて同梱または別アーカイブ
- `CaptureBridge.dll`
- `LICENSE`
- `THIRD_PARTY_NOTICES.txt`

※ `*.pdb`（デバッグシンボル）は配布パッケージから除外してください。

## 実行方法

1. 上記の実行環境（.NET 10 Desktop Runtime x64 / VC++ Redistributable x64）をインストールします。
2. 配布 ZIP を任意のフォルダに展開します（`*.exe` と `CaptureBridge.dll` は同一フォルダに配置してください）。
3. 主目的として使う場合は `TwinCamCaptureFor3D.exe`、単体テスト・切り分けを行う場合は `TwinCamCaptureFor3D_Mono.exe` を起動します。

## 開発環境・ビルド方法

- **OS / ツール**: Windows (x64)、.NET SDK 10.x（`net10.0-windows`、WPF）、MSVC ツールセット（C++20）[cite: 4, 5, 8]
- **プロジェクトファイル**
  - Twin: `TwinCamCaptureFor3D.csproj`
  - Mono: `MonoCamCaptureFor3D.csproj`
  - ネイティブ DLL: `build-dll.bat`

### 1. ネイティブ DLL のビルド

.\build-dll.bat Release

## 各動作確認
.\powershell -NoProfile -ExecutionPolicy Bypass -File .\build-mono.ps1 -Configuration Debug -Run  
.\powershell -NoProfile -ExecutionPolicy Bypass -File .\build-twin.ps1 -Configuration Debug -Run  

### 2. アプリの発行（フレームワーク依存・CaptureBridge.dll 分離）

# Twin（主目的）
$outTwin = ".\publish_twin\win-x64-fd"  
dotnet publish .\TwinCamCaptureFor3D.csproj -c Release -r win-x64 --self-contained false -o $outTwin  
Copy-Item ".\lib\build\CaptureBridge.dll" -Destination $outTwin -Force  

# Mono（単体テスト・検証用）
$outMono = ".\publish_mono\win-x64-fd"  
dotnet publish .\mono\MonoCamCaptureFor3D.csproj -c Release -r win-x64 --self-contained false -o $outMono  
Copy-Item ".\lib\build\CaptureBridge.dll" -Destination $outMono -Force  

## ライセンス・免責事項

プロジェクトライセンス: MIT License（LICENSE 参照）  

サードパーティ／プラットフォーム通知: THIRD_PARTY_NOTICES.txt およびアプリ内の「ライセンス」画面を参照してください。コピーレフト（GPL/AGPL 等）ライブラリの同梱・静的リンクは行っていません。

免責事項: 本ソフトウェアは「現状有姿（AS IS）」で提供されます。録画データの欠損、フレーム落ち、デバイスドライバの不具合、ハードウェア負荷やその他いかなる損害についても、作者は責任を負いません。業務・重要用途での利用時は事前に十分な検証を行ってください。

作成者または著作権保持者は、本ソフトウエアの利用によって生じた損害の一切の責任を負わないものとします。  
フリーソフトとして公開するため、MIT License　を適用します。  
.
