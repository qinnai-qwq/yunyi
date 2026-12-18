"""把 git 提交历史渲染成一个本地网页（SVG 分支图 + 提交列表）。

用法:
    python tools/gitgraph.py [输出路径]

默认输出到 tools/smoke/out/gitgraph.html，然后自己用浏览器打开。
零依赖，只用标准库 + git 命令。
"""
import html
import os
import subprocess
import sys

SEP = '\x1f'
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_OUT = os.path.join(ROOT, 'tools', 'smoke', 'out', 'gitgraph.html')

ROW_H = 27
LANE_W = 22
RADIUS = 5
PALETTE = ['#2C5FB3', '#0E9488', '#7C3AED', '#B4720A',
           '#DC4545', '#17A34A', '#C2410C', '#0E7490']


def git(*args):
    return subprocess.run(['git'] + list(args), cwd=ROOT,
                          capture_output=True, text=True,
                          encoding='utf-8', errors='replace').stdout


def load_commits():
    fmt = SEP.join(['%H', '%P', '%an', '%ad', '%s', '%D'])
    out = git('log', '--all', '--date-order', '--date=format:%Y-%m-%d %H:%M',
              '--pretty=format:' + fmt)
    commits = []
    for line in out.splitlines():
        if not line.strip():
            continue
        parts = line.split(SEP)
        if len(parts) < 6:
            continue
        h, parents, author, date, subject, refs = parts[:6]
        commits.append({
            'hash': h,
            'parents': parents.split() if parents.strip() else [],
            'author': author,
            'date': date,
            'subject': subject,
            'refs': [r.strip() for r in refs.split(',')] if refs.strip() else [],
        })
    return commits


def layout(commits):
    """给每个提交分一条泳道，返回 max_lane。"""
    lanes = []           # 每条泳道下一个要放的 commit hash（None = 空）
    for c in commits:
        if c['hash'] in lanes:
            lane = lanes.index(c['hash'])
        else:
            lane = len(lanes)
            lanes.append(None)
        c['lane'] = lane

        # 合并进来的历史：如果别的泳道也在等这个 commit，就把它们并掉
        for i, v in enumerate(lanes):
            if i != lane and v == c['hash']:
                lanes[i] = None

        if c['parents']:
            lanes[lane] = c['parents'][0]
            for p in c['parents'][1:]:
                if p in lanes:
                    continue
                lanes.append(p)
        else:
            lanes[lane] = None

        while lanes and lanes[-1] is None:
            lanes.pop()

    return max((c['lane'] for c in commits), default=0)


def build_html(commits):
    by_hash = {c['hash']: c for c in commits}
    max_lane = layout(commits)

    for i, c in enumerate(commits):
        c['row'] = i

    graph_w = (max_lane + 1) * LANE_W + 12
    graph_h = len(commits) * ROW_H

    def x(lane):
        return 6 + lane * LANE_W + LANE_W // 2

    def y(row):
        return row * ROW_H + ROW_H // 2

    edges = []
    for c in commits:
        for p_hash in c['parents']:
            p = by_hash.get(p_hash)
            if not p:
                continue
            color = PALETTE[p['lane'] % len(PALETTE)]
            x1, y1 = x(c['lane']), y(c['row'])
            x2, y2 = x(p['lane']), y(p['row'])
            if x1 == x2:
                d = 'M%d %d L%d %d' % (x1, y1, x2, y2)
            else:
                mid = (y1 + y2) / 2
                d = ('M%d %d C%d %d %d %d %d %d'
                     % (x1, y1, x1, mid, x2, mid, x2, y2))
            edges.append('<path d="%s" fill="none" stroke="%s" stroke-width="1.8" '
                         'stroke-opacity="0.85"/>' % (d, color))

    dots = []
    for c in commits:
        color = PALETTE[c['lane'] % len(PALETTE)]
        has_ref = bool(c['refs'])
        dots.append('<circle cx="%d" cy="%d" r="%d" fill="%s" stroke="#fff" '
                    'stroke-width="%s"/>'
                    % (x(c['lane']), y(c['row']),
                       RADIUS + (1 if has_ref else 0), color,
                       2.5 if has_ref else 1.5))

    rows = []
    for c in commits:
        refs = ''.join('<span class="ref">%s</span>' % html.escape(r)
                       for r in c['refs'])
        rows.append(
            '<div class="row">'
            '<span class="hash">%s</span>'
            '%s'
            '<span class="subject">%s</span>'
            '<span class="meta">%s · %s</span>'
            '</div>'
            % (html.escape(c['hash'][:8]), refs,
               html.escape(c['subject']), html.escape(c['author']),
               html.escape(c['date'])))

    branch = git('rev-parse', '--abbrev-ref', 'HEAD').strip()
    total = len(commits)
    title = os.path.basename(ROOT)

    return '''<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<title>%(title)s · 提交图</title>
<style>
  :root { color-scheme: light; }
  * { box-sizing: border-box; }
  body {
    margin: 0; padding: 24px 28px 40px;
    font-family: "Segoe UI", "Microsoft YaHei UI", sans-serif;
    background: #F3F5F8; color: #151A22;
  }
  h1 { margin: 0 0 4px; font-size: 20px; }
  .sub { color: #5B6472; font-size: 12.5px; margin-bottom: 18px; }
  .sub code { background: #E7EBF1; padding: 1px 6px; border-radius: 4px; }
  .card {
    display: flex; background: #fff; border: 1px solid #E2E6EC;
    border-radius: 12px; overflow: hidden;
    box-shadow: 0 1px 3px rgba(20, 30, 50, 0.05);
  }
  .graph { flex: none; background: #FBFCFE; border-right: 1px solid #E2E6EC; }
  .list { flex: 1; min-width: 0; }
  .row {
    height: %(rowh)dpx; display: flex; align-items: center; gap: 10px;
    padding: 0 14px; border-bottom: 1px solid #F0F2F6;
    font-size: 13px; white-space: nowrap;
  }
  .row:last-child { border-bottom: none; }
  .row:hover { background: #F6F8FC; }
  .hash {
    font-family: "Cascadia Code", Consolas, monospace; font-size: 11.5px;
    color: #7A8494; flex: none;
  }
  .subject { overflow: hidden; text-overflow: ellipsis; }
  .meta { margin-left: auto; color: #98A1AC; font-size: 11.5px; flex: none; }
  .ref {
    flex: none; font-size: 11px; font-weight: 600; padding: 1px 7px;
    border-radius: 999px; background: #EAF0FB; color: #2C5FB3;
  }
</style>
</head>
<body>
  <h1>%(title)s</h1>
  <div class="sub">当前分支 <code>%(branch)s</code> · 共 <b>%(total)d</b> 个提交（含所有分支和标签）</div>
  <div class="card">
    <svg class="graph" width="%(gw)d" height="%(gh)d" viewBox="0 0 %(gw)d %(gh)d">
      %(edges)s
      %(dots)s
    </svg>
    <div class="list">%(rows)s</div>
  </div>
</body>
</html>
''' % {
        'title': html.escape(title),
        'branch': html.escape(branch),
        'total': total,
        'rowh': ROW_H,
        'gw': graph_w,
        'gh': graph_h,
        'edges': ''.join(edges),
        'dots': ''.join(dots),
        'rows': ''.join(rows),
    }


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_OUT
    commits = load_commits()
    if not commits:
        print('没有读到提交，确认这里是个 git 仓库')
        return 1
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, 'w', encoding='utf-8') as f:
        f.write(build_html(commits))
    print(out)
    return 0


if __name__ == '__main__':
    sys.exit(main())
