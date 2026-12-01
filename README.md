# PrtEasyServer

Native C++ Windows network print server for local USB and Windows-installed printers, with RAW 9100 TCP/IP printing, Apple AirPrint and Android IPP support.

[![Downloads](https://img.shields.io/github/downloads/Terence0816/Windows-PrtEasyServer/total?label=Downloads&color=1f6feb)](https://github.com/Terence0816/Windows-PrtEasyServer/releases) | [Releases](https://github.com/Terence0816/Windows-PrtEasyServer/releases) | [Latest Release](https://github.com/Terence0816/Windows-PrtEasyServer/releases/latest) | [MIT License](./LICENSE)

English | [繁體中文](#zh-tw)

PrtEasyServer turns a Windows PC into a lightweight RAW 9100 / TCP/IP printer server, so client PCs can install shared printers through a standard IP port without SMB printer sharing, Windows network neighborhood prompts, or account/password dialogs.

> **Version v2.1.3.0** — Fixes the mDNS feedback loop reported in Issue #7 while retaining AirPrint / Android IPP, source IP identification and EXE version information. Visit [Releases](https://github.com/Terence0816/Windows-PrtEasyServer/releases) for available downloads.

## Version History

### v2.1.3.0 — mDNS feedback-loop fix (2026-12-01)

- Fix the multicast DNS feedback loop reported in [Issue #7](https://github.com/Terence0816/Windows-PrtEasyServer/issues/7). Ignore incoming DNS responses (QR=1) before generating any reply, including replies from the local machine or another server.
- Parse actual DNS questions instead of searching packet payloads for service strings. Validate DNS name compression and support legitimate AirPrint/IPP browse, instance SRV/TXT, QU and legacy unicast queries.
- Limit all mDNS transmission attempts to 64 packets per rolling second, throttle repeated multicast browse queries for the same interface/service, and add randomized multicast response delays.
- Improve multi-interface discovery: advertise on successfully joined multicast-capable IPv4 interfaces, and choose the matching on-link subnet for replies. Preserve normal local discovery and valid virtual LANs.
- Preserve RAW/EMF printing, AirPrint/Android IPP, source-IP print job names and executable version metadata.
- Include C++17 regression tests for the response-loop fix, malformed packets, legitimate queries and rate limiting.

### v2.1.2.0 — Source IP identification (2026-12-01)

- Show the connecting client's IPv4 address at the beginning of the Windows print queue document title, for example `192.168.1.55 - PrtEasyServer RAW Job`.
- Apply the prefix to RAW/EMF, Apple Raster (URF), and mobile JPEG/PNG jobs. Each job uses its own TCP peer address, including when several clients print at once.
- Include the source IP in mobile print submission logs. PDF printing through an external viewer uses an IP-prefixed temporary filename where possible; the final Windows job title depends on that viewer.
- Preserve existing printer settings and TCP ports. Existing Windows clients do not need to reinstall printers to obtain the new queue titles.
- Restore Windows EXE metadata: file description, file/product version, copyright, product name and original filename. The build automatically generates and verifies these properties.

### v2.1.1.0 — AirPrint / Android IPP integration

Cumulative changes since v2.0.0.0 (incorporating the AirPrint modification shared by **v60i on APK.TW**):

- Add Apple AirPrint / Android IPP printing with mDNS/Bonjour discovery on the same LAN.
- Add URF, JPEG and PNG rendering through Windows GDI/GDI+, plus PDF submission via the installed PDF viewer's `printto` action.
- Support IPP Print-Job, Validate-Job, Get-Printer-Attributes, Get-Job-Attributes and Get-Jobs; assign separate job IDs and retain up to 96 submitted jobs in memory.
- Add an application setting to enable or disable mobile printing (enabled by default; restart the server after changing it).
- Detect incoming EMF and Samsung QPDL/SPL as well as RAW data, and select a compatible printer datatype based on the installed print processor.
- Optimize newly installed TCP/IP print queues for the RAW datatype when the printer uses WinPrint; retain a WMI fallback for older systems.
- Improve driver ZIP export by recursively counting archived files and detecting incomplete ZIP creation.
- Handle HTTP Content-Length, chunked requests and 100-continue; limit RAW jobs to 256 MiB, HTTP/IPP request bodies to 64 MiB, and simultaneous client connections to 32. Add 120-second socket timeouts and serialize mobile rendering.
- Track client connections and wait for active workers to exit when stopping the server; fix log-message allocation cleanup when posting to the window fails.
- Restrict newly created firewall allow rules to the private network profile and add an mDNS rule (UDP 5353) when mobile printing is enabled.

### v2.0.0.0

- Major architecture update: the main application was rewritten from the original Python packaged version into a native C++ version.
- Faster startup and improved responsiveness.
- Main executable size reduced dramatically, from about 25 MB in the earliest version to about 728 KB.
- Removed the Python Runtime dependency for a cleaner and lighter runtime environment.
- Improved Windows 7 compatibility compared with the previous Python packaged version.
- Continued support for Windows 7 / 10 / 11.
- Added support for custom `.txt` language files.
- Built-in `tw` and `en` language templates are generated automatically, and users can add files such as `jp.txt` to switch the UI to additional languages.

### v1.2.0.0

- Added Windows 7 server-side support for printer hosting and driver package export.
- Added Windows 7 client-side support for installer BAT execution and automatic driver package installation.
- Reduced packaged file size significantly in the final Python-packaged generation.

### v1.1.1.0

- Replaced Base64 PowerShell launch flow with a readable UTF-8 embedded installer script.

### v1.1.0.0

- Added the built-in web page for installer BAT and driver package download.

### v1.0.0.0

- Initial public release of PrtEasyServer.

## Highlights

- Native C++ x64 main application
- RAW 9100 printer sharing over TCP/IP
- Built-in setup web page
- Automatic installer BAT generation
- Driver package download and installation flow
- Windows 7 / 10 / 11 support
- No Python Runtime dependency in the main application
- Custom language file support through external `.txt` files
- Apple AirPrint / Android IPP over the local network
- Client source IP displayed in Windows print queue document names

## Repository Layout

- `src/`: main C++ Win32 source code
- `assets/printer.ico`: application icon used by the native resources
- `assets/screenshots/`: README screenshots

## Build the full source package

The full v2.1.3.0 source package includes `PrtEasyServer.sln`, `PrtEasyServer.vcxproj`, `build_win64.bat` and version-resource scripts under `tools/`. Install Visual Studio 2022 or Build Tools with Desktop development with C++ and the Windows SDK. Run `build_win64.bat` (output: `build\PrtEasyServer.exe`) or open the solution and build Release | x64. Back up your existing EXE and config.json before upgrading.

## Notes and limitations

- Windows 7 / 10 / 11 are the intended target systems. Compatibility of mobile printing may vary with the device, Windows version and printer driver.
- IPP job completion records successful application-level submission, not verified physical printing. Windows spooler cancellation is not implemented via IPP.
- The full IPP media, color, duplex and copies options are not yet synchronized with the printer driver.
- An external PDF application must support `printto`; PDF queue names cannot be guaranteed.
- No IPP authentication or TLS. Use only in a trusted LAN; do not expose RAW/HTTP/IPP ports publicly.

The screenshots below are from v2.0 and may not show newer settings.

## English Screenshots

### English Main UI

![English Main UI](./assets/screenshots/ui-en-main-v2.png)

### English Web Page

![English Web Page](./assets/screenshots/web-en-v2.png)

### English Settings

![English Settings](./assets/screenshots/settings-en-v2.png)

## Custom Language Example: Japanese via `jp.txt`

The screenshots below show a Japanese UI created by manually adding a custom `jp.txt` language file. This means you can create your own `.txt` language file and use it to switch PrtEasyServer into another language without rebuilding the main program.

### Japanese Main UI via `jp.txt`

![Japanese Main UI via jp.txt](./assets/screenshots/ui-ja-custom-jp-txt-v2.png)

### Japanese Settings via `jp.txt`

![Japanese Settings via jp.txt](./assets/screenshots/settings-ja-custom-jp-txt-v2.png)

### Japanese Web Page via `jp.txt`

![Japanese Web Page via jp.txt](./assets/screenshots/web-ja-custom-jp-txt-v2.png)

## Download

- Release page: [Releases](https://github.com/Terence0816/Windows-PrtEasyServer/releases)
- Latest published version: [Download from GitHub Releases](https://github.com/Terence0816/Windows-PrtEasyServer/releases/latest)
- Previous `v2.0.0.0` build: [PrtEasyServer.exe](https://github.com/Terence0816/Windows-PrtEasyServer/releases/download/v2.0.0.0/PrtEasyServer.exe)
- GitHub release assets show the current download count for the official build

## Search Keywords

Apple AirPrint, Android IPP, Bonjour mDNS, source IP print queue, Windows RAW 9100 print server, native C++ print server, TCP/IP printer server, Windows network print server, local USB printer sharing, IP printer setup, no SMB printer sharing, custom language txt, Win32 print server

## License

This repository is released under the MIT License. See [LICENSE](./LICENSE).

Original project: [PrinterOne](https://github.com/xtieume/PrinterOne) — Copyright (c) 2025 xtieume@gmail.com.

---

<a id="zh-tw"></a>

# 繁體中文

PrtEasyServer 是輕量化的原生 C++ Windows 網路印表機伺服器，可把本機 USB 印表機或已安裝在 Windows 上的印表機轉成 TCP/IP 網路印表機。使用者可透過標準 IP 連接埠安裝印表機，不需要使用 Windows 網芳或 SMB 印表機分享，也不需要碰到帳號密碼提示。新版另整合 Apple AirPrint 與 Android IPP，讓行動裝置也能透過區域網路列印。

> **版本 v2.1.3.0** — 修正 Issue #7 的 mDNS 封包迴圈，保留 AirPrint／Android IPP、Windows 列印佇列來源 IP 顯示及完整 EXE 版本資訊。可從 [Releases](https://github.com/Terence0816/Windows-PrtEasyServer/releases) 下載已發佈版本。

## 版本更新紀錄

### v2.1.3.0 — 修正 mDNS 封包風暴（2026-12-01）

- 修正 [Issue #7](https://github.com/Terence0816/Windows-PrtEasyServer/issues/7) 回報的 mDNS 無限回覆迴圈。忽略 QR=1 的 DNS 回覆封包，避免本機與不同主機之間互相觸發回覆。
- 改為解析 DNS 標頭及實際查詢名稱，驗證壓縮名稱，支援正常的 AirPrint／IPP 探索、SRV/TXT、QU 與傳統單播查詢。
- mDNS 公告與回覆共用每秒最多 64 次傳送嘗試的滑動視窗上限，限制相同網卡與服務的重複多播探索，並加入隨機回覆延遲。
- 改善多網卡探索與回覆介面選擇，僅在成功加入多播群組的有效 IPv4 介面公告，保留正常本機探索及有效的虛擬區域網路。
- 保留 RAW／EMF、AirPrint／Android IPP、列印來源 IP、EXE 版本資訊等既有功能。
- 新增 C++17 回歸測試，涵蓋回覆迴圈、異常封包、正常查詢及速率限制。

### v2.1.2.0 — 列印來源 IP 辨識（2026-12-01）

- Windows 列印佇列的文件名稱開頭顯示來源電腦 IP，例如 `192.168.1.55 - PrtEasyServer RAW Job`。
- RAW／EMF、AirPrint URF、手機 JPEG／PNG 列印均使用該筆 TCP 連線的實際來源 IPv4，多台裝置同時列印也能各自辨識。
- 手機列印送出結果的紀錄顯示來源 IP；PDF 透過外部閱讀器代印時，暫存檔名盡量加入 IP，佇列最終名稱仍由閱讀器決定。
- 保留原有印表機設定及連接埠；分享主機更新後，原有 Windows 用戶端不用重新安裝印表機即可看到新工作名稱。
- 補齊 Windows EXE 的詳細資料，包括檔案描述、檔案版本、產品版本、著作權、產品名稱與原始檔名；編譯時自動產生並驗證版本資訊。

### v2.1.1.0 — AirPrint／Android IPP 整合

自 v2.0.0.0 起的累積更新（整合 **APK.TW 網友 v60i 提供的 AirPrint 修改版**）：

- 新增 Apple AirPrint／Android IPP 手機列印，透過 mDNS／Bonjour 在同一區域網路自動探索印表機。
- 新增 URF（Apple Raster）、JPEG／PNG 的 Windows GDI/GDI+ 列印；PDF 使用已安裝閱讀器的 `printto` 功能。
- 支援 IPP 列印、驗證工作、查詢印表機能力與列印工作；每筆成功提交的工作使用獨立工作 ID，記憶體保留最近最多 96 筆工作。
- 設定新增「啟用 AirPrint／Android IPP」，預設開啟，修改後重新啟動伺服器即可套用。
- 新增 EMF、Samsung QPDL／SPL 與 RAW 資料辨識，依據本機列印處理器所支援的資料型別自動選擇。
- 安裝 TCP/IP 印表機時，若其列印處理器使用 WinPrint，嘗試將佇列最佳化為 RAW，並保留舊系統的 WMI 備援方式。
- 改善驅動程式 ZIP 打包流程，遞迴統計壓縮檔中的檔案並偵測打包不完整。
- 強化 HTTP 資料接收，支援 Content-Length、分塊傳輸及 100-continue；RAW 工作上限 256 MiB，HTTP／IPP 內容上限 64 MiB，同時連線上限 32 條，Socket 逾時 120 秒，手機轉譯採單工作處理。
- 改善伺服器停止時的連線與工作執行緒回收，修正視窗紀錄訊息傳送失敗時的記憶體清理。
- 新建防火牆允許規則限定私人網路，啟用手機列印時新增 mDNS（UDP 5353）規則。

### v2.0.0.0

- 本版本為重大架構更新，主程式已從原本的 Python 打包版本重寫為 C++ 原生版本。
- 主程式改以 C++ 重新編譯，啟動速度與操作反應更快。
- 主程式檔案大小大幅降低，從最初版本約 25MB 降至約 728KB。
- 移除對 Python Runtime 的依賴，執行環境更乾淨。
- 提升 Windows 7 相容性，較原本 Python 打包版本更不容易受到缺少元件或 Runtime 影響。
- 維持 Windows 7 / 10 / 11 支援。
- 支援自定義 `.txt` 語言檔。
- 內建 `tw` 與 `en` 語言模板會自動產生，使用者也可自行新增 `jp.txt` 等外部語言檔來切換介面語言。

### v1.2.0.0

- 支援 WIN7 伺服器端架設與打包印表機驅動程式。
- 支援 WIN7 連接端自動執行設定檔與驅動包安裝。
- Python 打包版本末期已大幅減少主程式檔案體積。

### v1.1.1.0

- 安裝 BAT 改為可讀的 UTF-8 明文嵌入式腳本流程。

### v1.1.0.0

- 新增內建網頁，可下載安裝 BAT 與驅動程式。

### v1.0.0.0

- PrtEasyServer 首次公開版本。

## 功能特色

- 原生 C++ x64 主程式
- RAW 9100 TCP/IP 印表機分享
- 內建安裝設定網頁
- 自動產生安裝 BAT
- 驅動程式下載與安裝流程
- 支援 Windows 7 / 10 / 11
- 主程式不再依賴 Python Runtime
- 支援外部 `.txt` 自定義語言檔
- 支援區域網路 Apple AirPrint／Android IPP 行動列印
- Windows 列印佇列的文件名稱顯示來源 IP

## 儲存庫結構

- `src/`：主要 C++ Win32 原始碼
- `assets/printer.ico`：原生資源檔使用的程式圖示
- `assets/screenshots/`：README 畫面截圖

## 完整原始碼編譯方式

v2.1.3.0 完整原始碼包包含 `PrtEasyServer.sln`、`PrtEasyServer.vcxproj`、`build_win64.bat` 及 `tools/` 下的版本資源工具。安裝 Visual Studio 2022 或 Build Tools 的「使用 C++ 的桌面開發」及 Windows SDK。執行 `build_win64.bat`（輸出 `build\PrtEasyServer.exe`），或開啟方案，選擇 Release | x64 建置。更新前請先備份原有 EXE 與 config.json。

## 使用注意事項與目前限制

- 目標系統為 Windows 7／10／11；行動列印相容性可能因裝置、Windows 版本及印表機驅動而異。
- IPP 工作完成表示程式已成功提交列印資料，不代表實體紙張已全部印出；目前未實作 IPP 遠端取消 Windows 列印工作。
- 紙張、雙面、份數及黑白等完整 IPP 設定尚未與各印表機驅動同步。
- PDF 需有支援 `printto` 的外部閱讀器，無法保證佇列顯示來源 IP。
- 未提供 IPP 認證或 TLS，應僅在可信任的內網使用，請勿將 RAW／HTTP／IPP 服務暴露至外網。

以下圖片為 v2.0 版畫面，可能未包含新版設定。

## 中文畫面

### 中文主介面

![中文主介面](./assets/screenshots/ui-zh-tw-main-v2.png)

### 中文網頁

![中文網頁](./assets/screenshots/web-zh-tw-v2.png)

### 繁體設定頁

![繁體設定頁](./assets/screenshots/settings-zh-tw-v2.png)

## 自定義語言範例：手動新增 `jp.txt`

以下畫面示範的是手動新增 `jp.txt` 後切換出的日文介面。也就是說，你可以自行建立其他 `.txt` 語言檔，配合 PrtEasyServer 做額外語言切換，不需要重新編譯主程式。

### 日文主介面（手動建立 `jp.txt`）

![日文主介面（手動建立 jp.txt）](./assets/screenshots/ui-ja-custom-jp-txt-v2.png)

### 日文設定頁（手動建立 `jp.txt`）

![日文設定頁（手動建立 jp.txt）](./assets/screenshots/settings-ja-custom-jp-txt-v2.png)

### 日文網頁（手動建立 `jp.txt`）

![日文網頁（手動建立 jp.txt）](./assets/screenshots/web-ja-custom-jp-txt-v2.png)

## 下載

- 版本下載頁面：[Releases](https://github.com/Terence0816/Windows-PrtEasyServer/releases)
- 最新已發佈版本：[前往 GitHub 下載](https://github.com/Terence0816/Windows-PrtEasyServer/releases/latest)
- 舊版 `v2.0.0.0`：[PrtEasyServer.exe](https://github.com/Terence0816/Windows-PrtEasyServer/releases/download/v2.0.0.0/PrtEasyServer.exe)
- GitHub 發行頁右側可查看目前的下載次數

## 搜尋關鍵字

Apple AirPrint、Android IPP、Bonjour mDNS、來源 IP 列印佇列、Windows RAW 9100 印表機伺服器、C++ 印表機伺服器、TCP/IP 印表機伺服器、Windows 網路印表機伺服器、USB 印表機分享、IP 印表機安裝、自定義語言 txt、無 SMB 分享、Win32 印表機分享

## 授權

本儲存庫使用 MIT License，詳見 [LICENSE](./LICENSE)。

原始專案：[PrinterOne](https://github.com/xtieume/PrinterOne) — Copyright (c) 2025 xtieume@gmail.com。
