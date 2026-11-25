#!/usr/bin/env python3
"""Elden App Manager — list, install (drag .ipa files in) and uninstall apps on the Elden tablet over Wi-Fi.

Talks to unixnu-appinstd on the tablet (port 8080; v23c3f+ for the list and uninstall):
  GET /apps         installed user apps
  POST /install     raw .ipa body
  POST /uninstall?bundle=<id>
  GET /shot         screenshot
LAN requests need the appinstd token. From v23c3f it is kept across boots, so it is entered once; the tablet shows it at
http://127.0.0.1:8080 in Safari, and the USB console prints it as "APPINSTD: listening ... LAN token=XXXX".

Double-click (Finder): interactive menu.  Command line:
  elden-apps.py --list | --install a.ipa [b.ipa ...] | --uninstall <bundle id> [...] | --shot
"""
import argparse
import glob
import http.client
import json
import os
import re
import shlex
import sys
import time
import urllib.parse
from pathlib import Path

CONFIG = Path.home() / '.elden-apps.json'
DEFAULT_HOST = os.environ.get('ELDEN_TABLET_HOST', '')
USB_LOGS = os.environ.get('ELDEN_USB_LOG_GLOB', '')
PORT = 8080

# ---------------------------------------------------------------- config / token

def load_config():
    try:
        return json.loads(CONFIG.read_text())
    except Exception:
        return {}


def save_config(cfg):
    CONFIG.write_text(json.dumps(cfg, indent=2) + '\n')
    os.chmod(CONFIG, 0o600)


def token_from_usb_logs():
    if not USB_LOGS:
        return None
    logs = sorted(glob.glob(USB_LOGS), key=lambda p: os.path.getmtime(p), reverse=True)[:3]
    for log in logs:
        try:
            found = re.findall(rb'APPINSTD: listening[^\n]*LAN token=([0-9A-F]{12})', Path(log).read_bytes())
        except OSError:
            continue
        if found:
            return found[-1].decode()
    return None


class Unauthorized(Exception):
    pass


class Tablet:
    def __init__(self, cfg):
        self.cfg = cfg
        self.host = cfg.get('host', DEFAULT_HOST)
        self.token = cfg.get('token') or token_from_usb_logs() or ''

    def request(self, method, path, body=None, timeout=30, headers=None, progress=None):
        conn = http.client.HTTPConnection(self.host, PORT, timeout=timeout)
        h = {'X-Token': self.token}
        h.update(headers or {})
        if body is None:
            conn.request(method, path, headers=h)
        else:
            # Streamed upload with progress (body: (file object, size)).
            f, size = body
            h['Content-Length'] = str(size)
            h.setdefault('Content-Type', 'application/octet-stream')
            conn.putrequest(method, path)
            for k, v in h.items():
                conn.putheader(k, v)
            conn.endheaders()
            sent = 0
            while True:
                chunk = f.read(1 << 20)
                if not chunk:
                    break
                conn.send(chunk)
                sent += len(chunk)
                if progress:
                    progress(sent, size)
        r = conn.getresponse()
        data = r.read()
        conn.close()
        if r.status == 401:
            raise Unauthorized()
        return r.status, data

    def json(self, method, path, **kw):
        status, data = self.request(method, path, **kw)
        try:
            obj = json.loads(data.decode() or '{}')
        except ValueError:
            obj = {'ok': False, 'error': data[:200].decode(errors='replace')}
        if status == 404 and path.startswith(('/apps', '/uninstall')):
            obj = {'ok': False, 'error': '平板上的 appinstd 版本太旧（需要 v23c3f 及以后的镜像）'}
        return obj

    def apps(self):
        r = self.json('GET', '/apps')
        if not r.get('ok'):
            raise RuntimeError(r.get('error') or 'list failed')
        return r['apps']

    def install(self, ipa: Path):
        size = ipa.stat().st_size
        t0 = time.time()

        def bar(sent, total):
            pct = sent * 100 // max(total, 1)
            speed = sent / max(time.time() - t0, 0.001) / 1048576
            sys.stdout.write(f'\r  上传 {pct:3d}%  {sent / 1048576:7.1f}/{total / 1048576:.1f} MB  {speed:5.1f} MB/s')
            sys.stdout.flush()

        with ipa.open('rb') as f:
            r = self.json('POST', '/install', body=(f, size), timeout=600, progress=bar)
        sys.stdout.write('\r' + ' ' * 70 + '\r')
        return r

    def uninstall(self, bundle_id):
        return self.json('POST', '/uninstall?bundle=' + urllib.parse.quote(bundle_id), timeout=180)

    def shot(self, out: Path):
        status, data = self.request('GET', '/shot?div=1', timeout=30)
        if status != 200:
            raise RuntimeError(data[:200].decode(errors='replace'))
        out.write_bytes(data)


def ensure_token(tablet: Tablet, interactive: bool):
    """GET /token answers 401 for a wrong token (404 on appinstd before v23c3f, which is fine too); asks again until it works."""
    while True:
        try:
            tablet.request('GET', '/token', timeout=8)
            tablet.cfg['token'] = tablet.token
            tablet.cfg['host'] = tablet.host
            save_config(tablet.cfg)
            return True
        except Unauthorized:
            fresh = token_from_usb_logs()
            if fresh and fresh != tablet.token:
                tablet.token = fresh
                continue
            if not interactive:
                sys.exit('令牌无效：先双击运行一次输入令牌（平板 Safari 打开 http://127.0.0.1:8080 可看到）')
            print('\n需要平板的安装令牌（12 位）。在平板上用 Safari 打开 http://127.0.0.1:8080 ，页面底部会显示。')
            t = input('令牌: ').strip().upper()
            if t:
                tablet.token = t
        except OSError as e:
            if not tablet.host:
                if not interactive:
                    sys.exit('Set --host or ELDEN_TABLET_HOST')
            if not interactive:
                sys.exit(f'Cannot connect to tablet {tablet.host}:{PORT}: {e}')
            print(f'\n连不上平板 {tablet.host}:{PORT}（{e}）。平板开机并连上同一个 Wi-Fi 了吗？')
            h = input(f'回车重试，或输入新的平板 IP（当前 {tablet.host}）: ').strip()
            if h:
                tablet.host = h

# ---------------------------------------------------------------- UI

def human(n):
    for unit in ('B', 'KB', 'MB', 'GB'):
        if n < 1024 or unit == 'GB':
            return f'{n:.0f} {unit}' if unit == 'B' else f'{n:.1f} {unit}'
        n /= 1024


def width(s):
    return sum(2 if ord(c) > 0x2E7F else 1 for c in s)


def pad(s, w):
    s = str(s)
    while width(s) > w:
        s = s[:-1]
    return s + ' ' * (w - width(s))


def print_apps(apps):
    print(f'\n {pad("#", 3)} {pad("名称", 22)} {pad("包名", 34)} {pad("版本", 10)} {pad("大小", 9)} 安装时间')
    print(' ' + '-' * 96)
    for i, a in enumerate(apps, 1):
        when = time.strftime('%m-%d %H:%M', time.localtime(a.get('installed', 0)))
        print(f' {pad(i, 3)} {pad(a["name"], 22)} {pad(a["bundleId"], 34)} {pad(a.get("version", ""), 10)} '
              f'{pad(human(a.get("bytes", 0)), 9)} {when}')
    if not apps:
        print('  （没有用户安装的 app）')


def ipas_from(paths):
    out = []
    for p in paths:
        p = Path(os.path.expanduser(p))
        if p.is_dir():
            out += sorted(p.glob('*.ipa'))
        elif p.suffix.lower() == '.ipa' and p.is_file():
            out.append(p)
        else:
            print(f'  跳过（不是 .ipa 文件）: {p}')
    return out


def do_install(tablet, ipas):
    ok = 0
    for ipa in ipas:
        print(f'\n安装 {ipa.name}（{human(ipa.stat().st_size)}）')
        try:
            r = tablet.install(ipa)
        except OSError as e:
            r = {'ok': False, 'error': str(e)}
        if r.get('ok'):
            ok += 1
            print(f'  ✓ 安装成功 {r.get("bundleId") or r.get("bundle_id") or ""}')
        else:
            print(f'  ✗ 安装失败：{r.get("error") or r}')
    return ok


def do_uninstall(tablet, targets):
    for a in targets:
        print(f'卸载 {a["name"]}（{a["bundleId"]}）…', end=' ', flush=True)
        try:
            r = tablet.uninstall(a['bundleId'])
        except OSError as e:
            r = {'ok': False, 'error': str(e)}
        print('✓' if r.get('ok') else f'✗ {r.get("error") or r}')


def is_apple(a):
    return a['bundleId'].startswith('com.apple.')


def menu(tablet):
    show_all = False
    while True:
        try:
            every = tablet.apps()
        except (RuntimeError, OSError) as e:
            print(f'\n列表读取失败：{e}')
            every = []
        # Apple's removable built-in apps (App Store, Books, ...) live with the user apps; hidden unless asked for.
        apps = every if show_all else [a for a in every if not is_apple(a)]
        hidden = len(every) - len(apps)
        print(f'\n===== 平板 {tablet.host} · {len(apps)} 个 app' + (f'（另有 {hidden} 个苹果自带 app，输入 a 显示）' if hidden else '') + ' =====')
        print_apps(apps)
        print('\n  把 .ipa（可多个，或一个文件夹）拖进这个窗口后按回车 → 安装')
        print('  d 编号…  卸载（如 d 3 或 d 2 5 7）    a 显示/隐藏苹果自带 app    s 截图到桌面    r 刷新    q 退出')
        try:
            line = input('> ').strip()
        except (EOFError, KeyboardInterrupt):
            print()
            return
        if not line or line == 'r':
            continue
        if line == 'q':
            return
        if line == 'a':
            show_all = not show_all
            continue
        if line == 's':
            out = Path.home() / 'Desktop' / time.strftime('elden-screenshot-%Y%m%d-%H%M%S.jpg')
            try:
                tablet.shot(out)
                print(f'  已保存 {out}')
            except (RuntimeError, OSError) as e:
                print(f'  截图失败：{e}')
            continue
        m = re.fullmatch(r'[dD]\s+([\d\s,]+)', line)
        if m:
            nums = [int(x) for x in re.split(r'[\s,]+', m.group(1).strip()) if x]
            bad = [n for n in nums if not 1 <= n <= len(apps)]
            if bad or not nums:
                print(f'  编号不对：{bad or "（空）"}')
                continue
            targets = [apps[n - 1] for n in dict.fromkeys(nums)]
            print('  将卸载：' + '、'.join(f'{a["name"]}' for a in targets))
            if any(is_apple(a) for a in targets):
                if input('  其中有苹果自带 app，确认要删就输入 yes: ').strip().lower() == 'yes':
                    do_uninstall(tablet, targets)
            elif input('  确认？(y/N) ').strip().lower() == 'y':
                do_uninstall(tablet, targets)
            continue
        try:
            paths = shlex.split(line)
        except ValueError:
            paths = [line]
        ipas = ipas_from(paths)
        if ipas:
            do_install(tablet, ipas)
        else:
            print('  没认出命令，也不是 .ipa 文件')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--host')
    ap.add_argument('--token')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--install', nargs='+', metavar='IPA')
    ap.add_argument('--uninstall', nargs='+', metavar='BUNDLE_ID')
    ap.add_argument('--shot', action='store_true')
    ap.add_argument('--pause', action='store_true', help='wait for Enter before exiting (used by the drop icon)')
    a = ap.parse_args()
    cfg = load_config()
    tablet = Tablet(cfg)
    if a.host:
        tablet.host = a.host
    if a.token:
        tablet.token = a.token.upper()
    interactive = sys.stdin.isatty()
    ensure_token(tablet, interactive)
    try:
        if a.install:
            n = do_install(tablet, ipas_from(a.install))
            print(f'\n完成：{n} 个安装成功')
        elif a.uninstall:
            apps = {x['bundleId']: x for x in tablet.apps()}
            do_uninstall(tablet, [apps.get(b, {'name': b, 'bundleId': b}) for b in a.uninstall])
        elif a.list:
            print_apps(tablet.apps())
        elif a.shot:
            out = Path.home() / 'Desktop' / time.strftime('elden-screenshot-%Y%m%d-%H%M%S.jpg')
            tablet.shot(out)
            print(f'已保存 {out}')
        else:
            menu(tablet)
    except Unauthorized:
        cfg.pop('token', None)
        save_config(cfg)
        print('令牌失效了，下次运行会重新询问。')
    except (RuntimeError, OSError) as e:
        print(f'出错：{e}')
    if a.pause and interactive:
        input('\n按回车关闭窗口')


if __name__ == '__main__':
    main()
