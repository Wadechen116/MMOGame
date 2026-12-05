# 真實 TCP 伺服器 smoke 測試

`tests/server_smoke.py` 使用 Python 3 標準函式庫，直接連線真實 MMOGame Server。它以 `Shared/Protocol.h` 的 packed little-endian 格式送出封包：header 為 `<HI`，`size` 是 payload 長度；心跳 payload 為一 byte。

預設不啟動或停止伺服器。先建置並啟動本輪 Windows Server，再執行：

```powershell
python tests/server_smoke.py --host 127.0.0.1 --port 9000
```

也可以讓測試啟動並清理自己建立的子程序（僅限 localhost，可指定未占用的 port）：

```powershell
python tests/server_smoke.py --spawn .\build-server\Debug\MMOGameServer.exe --port 19000
```

實際 EXE 路徑請依建置輸出調整；需要已接上持久化且支援 `--db PATH --port N` 的新 Server。`--spawn` 為本次測試建立暫存資料夾，將 SQLite 資料庫、WAL 等附屬檔與日誌隔離在其中，不使用 EXE 旁的預設永久資料庫。子程序退出並關閉日誌後才移除暫存資料夾，避免 Windows 檔案仍開啟而清除失敗。

若 port 已占用，`--spawn` 會失敗，不會停止既有程序。測試僅清理自己的 socket 與自己啟動的子程序；不會依名稱殺除其他伺服器。Windows 使用新的 process group 並先送 CTRL_BREAK_EVENT，Linux 先送 SIGINT 讓伺服器正常存檔／關閉；逾時才以 terminate／kill 清理該子程序。子程序輸出暫存於檔案，避免 stdout pipe 填滿造成死鎖；失敗時印出尾段日誌。

WSL 也可執行 `python3 tests/server_smoke.py --host <Windows 主機位址>`；能否以 `127.0.0.1` 連到 Windows 程序取決於 WSL 網路設定。Windows 原生 Python 跑本機 Server 是最直接的端到端路徑。`--timeout` 預設每次操作 5 秒，可設 0.5–30 秒。

## 驗證內容

- 先明確註冊每個測試使用的隨機帳號，再登入；`Peer.login` 不會偷偷建立帳號。第一、第二與重連驗證帳號都各自註冊，可搭配真實帳號資料庫運行。Attach 模式會在指定伺服器建立測試帳號／角色，適用開發或測試環境。
- 不完整 header 加 EOF 能乾淨斷線；錯誤／過長 body 長度、未終止字串、未知 opcode、客戶端發送 S2C opcode 被斷線拒絕。
- 逐 byte 分開送出登入／建角封包，兩個玩家能入圖並觀察彼此。TCP 允許合併 write，因此此測試驗證真實網路情境，並不宣稱控制每次 `recv` 邊界。
- 單次 write 合併三個心跳仍分別收到 ACK。
- 小距離合法移動會廣播到另一玩家；超距移動會對發送者回傳有限、未瞬移至請求目標的權威座標。
- 登出後同批尾隨心跳、登入與建角不再被處理；另一玩家收到離場，重連仍可登入及心跳。

每個測試連線都有 deadline，異步怪物／世界事件會被略過，不把固定怪物位置、隨機 AI 或無關廣播當成驗收條件。任何檢查失敗以 exit code 1 結束，全部通過為 0。

本工具已改為配合真實註冊／登入契約，但它主要驗證 wire flow，不代表帳號安全、完整持久化或重啟還原通過；後者由 `tests/persistence_smoke.py` 另行驗證。它也不替代 MFC UI 人工驗證、壓力測試、完整遊戲功能測試或原版 Dekaron 客戶端相容性驗收。

先前 Windows 真實 TCP 的 14/14 通過，是接入持久化前的基線證據。本次帳號與隔離資料庫啟動流程更新，需等新核心 READY 後重新執行；不能沿用舊結果宣稱新版已通過。
