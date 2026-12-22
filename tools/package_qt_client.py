#!/usr/bin/env python3
"""Bundle the Windows Qt Widgets client using one matching MinGW Qt SDK."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--client", type=Path, required=True)
    parser.add_argument("--qt", type=Path, required=True, help="matching Qt MinGW SDK directory")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    client = args.client.resolve(strict=True)
    sdk = args.qt.resolve(strict=True)
    output = args.output.resolve()
    files = [(client, Path("MMOGameQtClient.exe"))]
    for name in ("Qt6Core.dll", "Qt6Gui.dll", "Qt6Network.dll", "Qt6Widgets.dll",
                 "libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll"):
        files.append((sdk / "bin" / name, Path(name)))
    for name in ("qwindows.dll", "qoffscreen.dll"):
        files.append((sdk / "plugins" / "platforms" / name, Path("plugins/platforms") / name))
    files.append((sdk / "plugins" / "tls" / "qschannelbackend.dll", Path("plugins/tls/qschannelbackend.dll")))
    # Validate every source before touching the destination.
    for source, _ in files:
        if not source.is_file():
            parser.error("required matching SDK file is missing: %s" % source.name)
    if output == sdk or sdk in output.parents or output in sdk.parents:
        parser.error("output must be separate from the SDK")
    # Query the actual binary; its identifiers come from Shared/ClientReleaseRules.h.
    # Never label an old executable with a newer source-manifest build number.
    try:
        result = subprocess.run([str(client), "--build-info"], check=True, capture_output=True,
                                text=True, timeout=10)
        release = json.loads(result.stdout)
        if set(release) != {"releaseProtocolVersion", "clientBuild"} or any(
                type(value) is not int or not 0 < value <= 0xFFFFFFFF for value in release.values()):
            raise ValueError("invalid release identifiers")
    except (OSError, subprocess.SubprocessError, ValueError, TypeError) as exc:
        parser.error("cannot verify client build metadata: " + str(exc))
    output.mkdir(parents=True, exist_ok=True)
    manifest = {}
    for source, relative in files:
        target = output / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
        manifest[relative.as_posix()] = hashlib.sha256(target.read_bytes()).hexdigest()
    (output / "qt.conf").write_text("[Paths]\nPrefix=.\nPlugins=plugins\n", encoding="utf-8")
    (output / "README.txt").write_text(
        "MMOGame native Qt client\n\n"
        "Keep this entire directory together. Run MMOGameQtClient.exe.\n"
        "Enter the game server address and port (default 9000), account, password\n"
        "and character name. Choose Create account for a new account, or Sign in.\n"
        "The server must include the matching capability-negotiation protocol.\n\n"
        "For a TLS-enabled endpoint, add --tls --tls-ca CA.pem\n"
        "--tls-peer-name server.example. Gateway frontend TLS is implemented.\n"
        "For a Gateway using route prefaces, also provide all three positive IDs:\n"
        "--gateway-world 1 --gateway-map 2 --gateway-region 1\n"
        "World/region IDs must fit INT64_MAX; map IDs must be 1-65535. The\n"
        "Gateway operator must allow the destination. Partial/invalid IDs fail\n"
        "before TCP. Login/heartbeats wait for verified TLS and route Ok.\n"
        "TCP, TLS and route setup share one five-second deadline. There is no\n"
        "plaintext fallback. Omitting all destination\n"
        "options preserves the existing fixed-route connection profile.\n"
        "Windows Schannel also uses Windows system trust; the CA file is not\n"
        "an exclusive certificate pin. Existing plain endpoints use the default mode.\n\n"
        "Secure Gateway profiles automatically negotiate portal support. A handoff\n"
        "reconnects to the same Gateway and selects the target, then completes\n"
        "target admission without resending your password. Target approval must\n"
        "precede world entry. Tickets stay in memory and owned buffers are wiped.\n"
        "Retries after a claim stay on the same stream and original deadline,\n"
        "with bounded backoff; a route-cache miss before claiming may reconnect.\n"
        "A broken claimed stream or refused finalization asks you to sign in\n"
        "again, retains the destination and clears the password field.\n\n"
        "Controls: WASD/arrows move relative to camera; click/hold ground to move.\n"
        "R toggles walk/run; right-drag rotates/tilts camera; wheel zooms.\n"
        "Select and double-click a monster or use Space to attack; E picks up; 1-4 skills.\n"
        "Chat, inventory, guild and rankings are in the sidebar tabs.\n"
        "P opens the Party tab: create a solo party, invite an online player,\n"
        "accept/decline, leave, kick or delegate leadership. Parties support\n"
        "up to seven members on one map; transferring leaves the party.\n"
        "Use the Party chat channel or prefix a message with ;. This requires\n"
        "a matching server. Party v2 displays authoritative HP/MaxHP, including\n"
        "your own character; unavailable Shield is shown as Not provided.\n"
        "Select a visible, living party member and choose Follow selected.\n"
        "Each player chooses their own target; followers stop about 1.5 units\n"
        "away and wait for the target to move. Stop following cancels it.\n"
        "Manual movement/attack/skill, death, leaving view or the party,\n"
        "transferring and logout also cancel it, with a reason in Party.\n"
        "Following does not use portals or track members outside your view.\n"
        "Use --party-version 1 with a legacy Party v1 server (no party HP).\n"
        "There is no implicit version fallback. Shield gameplay, cross-map\n"
        "membership and EXP/loot distribution modes remain pending.\n\n"
        "Death stops movement/combat and shows a Respawn overlay; chat/logout\n"
        "remain available. After a three-second cooldown, Respawn sends an empty\n"
        "request and waits for the server. A five-second pending timeout permits\n"
        "manual retry; no automatic retry occurs. Movement sequence stays\n"
        "monotonic across accepted respawns.\n\n"
        "Optional --adaptive-interpolation uses learned remote snapshot timing;\n"
        "the default remains fixed 100ms. Its 250ms target cap is not a network\n"
        "latency guarantee. Replay tests show latency/error tradeoffs, so this\n"
        "presentation option is experimental and does not change movement rules.\n\n"
        "The later 2026-12-09 snapshot-timing update passed Windows Qt 8/8\n"
        "tests in 51.86 seconds with freshly generated TLS fixtures. The\n"
        "real-server opt-in smoke learned cadence from a moving remote player\n"
        "through the local RTT100/jitter15 relay and verified both logouts.\n\n"
        "The 2026-12-09 item-visibility update passed Windows Qt 7/7 tests\n"
        "in 48.26 seconds. ItemLeave removes ground items from view without\n"
        "changing inventory, and re-entry can show the item again. An owned\n"
        "SQLite server smoke through a 100ms RTT / 15ms jitter byte-stream\n"
        "relay passed motion, action, chat and logout persistence checks.\n"
        "The relay is a local model, not packet-level loss or a real WAN.\n\n"
        "The earlier portal baseline passed 7/7 tests in 49.48 seconds: TLS/preface\n"
        "32 cases, portal 18 and portal UI 3, without failures, errors or skips.\n"
        "Qt/Gateway share Shared/RoutePrefaceCodec.h. Real PostgreSQL portal\n"
        "validation passed 1/1 in 10.78 seconds using Registry, two Maps,\n"
        "a TLS Gateway and Qt. This was single-host and offscreen; WAN, high\n"
        "availability and manual GUI play are not established by that run.\n"
        "Development prototype. Linux/macOS Qt builds remain unverified;\n"
        "GPU/RHI rendering is pending.\n",
        encoding="utf-8")
    (output / "操作說明.txt").write_text(
        "MMOGame 繁體中文用戶端（開發測試版）\n\n"
        "請保留整個資料夾，雙擊「啟動遊戲.cmd」。預設繁體中文；\n"
        "英文介面請使用 Start-English.cmd，或加上 --language en。\n"
        "輸入伺服器位址、連接埠（預設 9000）、帳號、密碼與角色名稱後登入；\n"
        "新帳號先按「建立帳號」。伺服器必須支援此用戶端的版本。\n"
        "本包不含帳號密碼；GM 測試帳號、位址及連接埠依伺服器交付說明。\n\n"
        "WASD／方向鍵或點擊地面移動；選怪後按空白鍵或右鍵攻擊。\n"
        "E 拾取附近物品，1–4 使用技能。B／I 背包、P 隊伍、G 公會。\n"
        "Enter 輸入聊天、Esc 回到地圖；輸入文字時不觸發遊戲快捷鍵。\n"
        "雷達顯示附近已接收的實體，點擊雷達不移動或攻擊。\n"
        "死亡及轉圖期間停止戰鬥操作，復活與技能結果由伺服器決定。\n"
        "隊伍預設使用 v2，顯示伺服器提供的生命資訊；護盾未提供時不顯示假數值。\n\n"
        "玩家名稱、聊天、物品名稱及自訂 GM 公告保留原文。\n"
        "使用系統微軟正黑體等字型，不需安裝字型。\n"
        "TLS／Gateway 設定請依伺服器管理者提供的 CA、名稱及目的地，\n"
        "透過啟動指令參數設定；詳細參數見 README.txt。\n"
        "本包為開發測試用途，GM 伺服器整合驗收另行記錄。\n",
        encoding="utf-8-sig")
    for launcher, language in (("啟動遊戲.cmd", "zh-TW"), ("Start-English.cmd", "en")):
        (output / launcher).write_text(
            '@echo off\nsetlocal DisableDelayedExpansion\ncd /d "%~dp0"\n'
            '"%~dp0MMOGameQtClient.exe" --language ' + language + ' %*\n',
            encoding="ascii", newline="\r\n")
    for name in ("qt.conf", "README.txt", "操作說明.txt", "啟動遊戲.cmd", "Start-English.cmd"):
        manifest[name] = hashlib.sha256((output / name).read_bytes()).hexdigest()
    (output / "release.json").write_text(json.dumps(release, indent=2) + "\n", encoding="utf-8")
    manifest["release.json"] = hashlib.sha256((output / "release.json").read_bytes()).hexdigest()
    (output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print("Packaged %s runtime files in %s" % (len(files), output))


if __name__ == "__main__":
    main()
