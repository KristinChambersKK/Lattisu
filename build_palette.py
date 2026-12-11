#!/usr/bin/env python3
# 生成 palette.html：同一套 Vocoder 布局，四种主色并排对照
import os

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'palette.html')

SCHEMES = [
    ('Clot',       '凝血',     '148,62,58'),
    ('Cinnabar',   '朱砂',     '205,134,122'),
    ('Copper',     '铜砂',     '200,158,116'),
    ('Amber',      '琥珀',     '214,180,112'),
    ('New Leaf',   '新叶',     '150,186,124'),
    ('Moss',       '苔青',     '132,160,126'),
    ('Jade',       '玉月',     '148,198,170'),
    ('Sea Glass',  '海玻璃',   '124,186,178'),
    ('Clear Aqua', '澄澈水蓝', '127,212,230'),
    ('Ink Blue',   '墨蓝',     '118,146,180'),
    ('Ultramarine','群青',     '130,140,202'),
    ('Violet',     '薄紫',     '170,156,204'),
    ('Rose',       '石英粉',   '212,168,180'),
    ('Slate',      '石板',     '146,152,166'),
    ('Stone Mist', '石雾',     '188,188,180'),
    ('Frost',      '霜白',     '208,216,224'),
    ('Xuan',       '玄',       '74,76,80'),
    ('Spectrum',   '虹',       '188,188,180', True),
]
RAINBOW = ['205,134,122', '200,158,116', '214,180,112', '132,160,126',
           '124,186,178', '118,146,180', '170,156,204', '212,168,180']

STATIC = [0.09, 0.21, 0.38, 0.57, 0.71, 0.67, 0.51, 0.63, 0.75, 0.69,
          0.53, 0.44, 0.50, 0.41, 0.31, 0.24, 0.19, 0.14, 0.10, 0.065]
PH = 156

CSS = """
html,body{margin:0;background:#0B0B0D;color:#e8eaee;
  font-family:-apple-system,'SF Pro Display','Helvetica Neue',sans-serif;
  -webkit-font-smoothing:antialiased;text-rendering:optimizeLegibility}
.page{max-width:940px;margin:0 auto;padding:34px 26px 60px}
h1{font-size:14px;font-weight:600;letter-spacing:.18em;color:#8e9096;margin:0 0 6px}
.sub{font-size:12px;color:#5f6268;margin:0 0 26px;line-height:1.6}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:24px 22px}

.card{position:relative}
.tag{display:flex;align-items:center;gap:8px;margin:0 0 9px}
.dot{width:9px;height:9px;border-radius:50%;flex:0 0 auto}
.tag b{font-size:11px;font-weight:600;letter-spacing:.13em;color:#c3c5ca}
.tag s{text-decoration:none;font-size:11px;color:#6a6d73}
.frame{width:390px;height:233px;overflow:hidden;border-radius:12px;
  box-shadow:0 10px 26px rgba(0,0,0,.55)}

/* ================= 面板 ================= */
.panel{position:relative;width:780px;background:#1C1C1F;
  border:.5px solid #303034;border-radius:22px;overflow:hidden;
  transform:scale(.5);transform-origin:top left}
.bloom{position:absolute;inset:0;pointer-events:none;
  background:radial-gradient(ellipse 130% 95% at 50% 30%,#fff 0%,transparent 70%);
  opacity:.06}
.vig{position:absolute;inset:0;pointer-events:none;
  background:radial-gradient(ellipse 140% 120% at 50% 45%,transparent 42%,rgba(6,6,8,.62) 100%)}
.inner{position:relative}
.gl{height:1px}

.halo{position:absolute;left:0;right:0;top:20px;height:240px;pointer-events:none;
  background:radial-gradient(ellipse 56% 48% at 50% 50%,
    rgba(var(--c),.075) 0%, rgba(var(--c),.024) 46%, transparent 74%)}

/* 顶栏 */
.topbar{height:44px;display:flex;align-items:center;padding:0 16px;
  background:rgba(32,32,36,.40);
  -webkit-backdrop-filter:blur(12px) saturate(.4);
  backdrop-filter:blur(12px) saturate(.4)}
.tb-name{font-size:12px;font-weight:500;color:#eceef2;letter-spacing:.18em;flex:0 0 auto}
.tb-preset{margin:0 auto;display:inline-flex;align-items:center;gap:6px;
  font-size:11px;color:#9a9ca1;letter-spacing:.10em}
.tb-preset i{font-style:normal;font-size:8px;color:#5f6167}
.tb-right{display:flex;align-items:center;gap:2px;flex:0 0 auto}
.tbtn{font:500 10.5px/1 -apple-system,sans-serif;letter-spacing:.10em;
  color:#7c7f85;background:transparent;border:0;padding:6px 9px}

/* 图像区 */
.stage{position:relative;height:190px;overflow:hidden}
.glowlayer{position:absolute;inset:0;pointer-events:none;
  background:radial-gradient(ellipse 82% 100% at 50% 64%,
    rgba(var(--c),.070) 0%, rgba(var(--c),.024) 44%, transparent 76%)}
.bands{position:absolute;left:26px;right:26px;bottom:16px;top:18px;
  display:flex;gap:3px;
  filter:drop-shadow(0 0 9px rgba(var(--c),.34))
         drop-shadow(0 0 28px rgba(var(--c),.13))
         drop-shadow(0 0 62px rgba(var(--c),.05))}
.band{position:relative;flex:1}
.stack{position:absolute;left:0;right:0;bottom:0}
.fill{position:absolute;inset:0;border-radius:2px 2px 0 0;
  background:linear-gradient(to top,rgba(var(--c),.14),rgba(var(--c),.80))}
.fill::after{content:'';position:absolute;inset:0;border-radius:inherit;
  background:linear-gradient(to top,transparent 18%,rgba(255,255,255,.30))}

.lvls{position:absolute;left:26px;right:26px;top:0;bottom:0;
  display:flex;gap:3px;pointer-events:none;z-index:5}
.lvls>div{position:relative;flex:1}
.blvl{position:absolute;left:0;right:0;top:40px;height:14px;transform:translateY(-7px)}
.blvl::after{content:'';position:absolute;left:.5px;right:.5px;top:6px;height:1.5px;
  border-radius:1px;background:rgba(228,230,234,.56)}

.base{position:absolute;left:26px;right:26px;bottom:16px;height:1px;
  background:linear-gradient(90deg,rgba(255,255,255,0) 0%,rgba(255,255,255,.12) 16%,rgba(255,255,255,.12) 84%,rgba(255,255,255,0) 100%)}

/* 第一行 */
.row1{display:flex;align-items:stretch;padding:0 8px;height:58px}
.cell{flex:1;display:flex;flex-direction:column;justify-content:center;
  padding:0 10px;position:relative;min-width:0}
.cell:nth-child(2){flex:1.18}
.cell + .cell::before{content:'';position:absolute;left:0;top:14px;bottom:14px;width:1px;
  background:linear-gradient(180deg,rgba(255,255,255,.15),rgba(255,255,255,0))}
.ck{font-size:10px;color:#7c7f85;letter-spacing:.09em;margin:0 0 4px;
  font-family:ui-monospace,SFMono-Regular,Menlo,monospace;text-transform:uppercase;
  white-space:nowrap}
.cv{font-size:13px;font-weight:500;color:#f0f1f3;margin:0;white-space:nowrap;
  font:500 13px/1.1 ui-monospace,SFMono-Regular,Menlo,monospace}
.cv em{font-style:normal;font-size:9.5px;color:#8b8d93;margin-left:2px;font-weight:400}
.seg{display:inline-flex;border:.5px solid rgba(255,255,255,.13);
  border-radius:6px;overflow:hidden;background:rgba(255,255,255,.02)}
.seg b,.seg i{font-style:normal;font-weight:500;font-size:10px;
  padding:3px 8px;color:#7c7f85;letter-spacing:.05em}
.seg b.on{background:rgba(var(--c),.16);color:#f0f1f3}
.icorow{display:inline-flex;gap:6px}
.ic{width:27px;height:23px;display:inline-flex;align-items:center;justify-content:center;
  background:transparent;border:.5px solid rgba(255,255,255,.10);border-radius:5px;
  color:#7c7f85;padding:0}

/* 模块区 */
.mods{display:grid;grid-template-columns:214px 1px 264px 1px 1fr;
  height:170px;padding:0 8px}
.vl{width:1px;margin:12px 0;
  background:linear-gradient(180deg,rgba(255,255,255,.14),rgba(255,255,255,0))}
.mod{padding:13px 13px 12px;display:flex;flex-direction:column;
  min-height:0;overflow:hidden;position:relative}
.mod-ic{position:absolute;top:10px;right:10px;opacity:.42}
.mtitle{font-size:10.5px;letter-spacing:.13em;color:#d8dade;margin:0 0 10px;font-weight:500}
.selrow{display:flex;align-items:center;gap:6px}
.sel{flex:1;min-width:0;height:26px;box-sizing:border-box;
  display:flex;align-items:center;justify-content:space-between;
  background:rgba(8,8,10,.55);border:.5px solid rgba(255,255,255,.20);
  border-radius:5px;padding:0 8px}
.sel i{font-style:normal;font-size:7px;color:#9a9ca1;margin-left:8px;flex:0 0 auto}
.tgl{font:500 9.5px/1 ui-monospace,SFMono-Regular,Menlo,monospace;
  letter-spacing:.08em;color:#7c7f85;background:transparent;
  border:.5px solid rgba(255,255,255,.13);border-radius:5px;
  padding:6px 8px;flex:0 0 auto}
.divl{height:1px;margin:13px 0 11px;
  background:linear-gradient(90deg,rgba(255,255,255,.11),rgba(255,255,255,.02))}
.mrow{display:flex;gap:14px;flex:1;min-height:0;align-items:stretch}
.hilo{flex:1;display:flex;flex-direction:column;justify-content:center;gap:15px}
.hi{display:flex;align-items:baseline;justify-content:space-between;margin:0 0 5px}
.hi span{font-size:10px;color:#7c7f85;letter-spacing:.04em}
.hi b{font:500 11px/1 ui-monospace,SFMono-Regular,Menlo,monospace;color:#f0f1f3}
.hi b s{text-decoration:none;font-size:9px;color:#8b8d93;margin-left:1px;font-weight:400}
.pn{font-size:10px;color:#7c7f85;letter-spacing:.04em;margin:0}
.bar{height:2px;background:rgba(255,255,255,.09);border-radius:1px;overflow:hidden}
.bar>i{display:block;height:2px;background:rgba(var(--c),.72);border-radius:1px}
.fader{width:30px;display:flex;flex-direction:column;align-items:center;flex:0 0 auto}
.fader .pn{display:block;margin:0 0 6px;font-size:9px;letter-spacing:.10em}
.ftrack{width:4px;flex:1;min-height:30px;background:rgba(255,255,255,.075);
  border-radius:2px;position:relative}
.ftrack i{position:absolute;left:0;right:0;bottom:0;height:46%;border-radius:2px;
  background:linear-gradient(to top,rgba(var(--c),.22),rgba(var(--c),.62))}
.ftrack i::after{content:'';position:absolute;left:-2px;right:-2px;top:0;height:1.5px;
  background:rgba(var(--c),.95);border-radius:1px;box-shadow:0 0 6px rgba(var(--c),.5)}
.fader .fv{margin:6px 0 0;font:500 9.5px/1 ui-monospace,SFMono-Regular,Menlo,monospace;
  color:#9a9ca1}

.six{display:grid;grid-template-columns:1fr 1fr 1fr;
  grid-template-rows:1fr 1fr;column-gap:15px;row-gap:0;
  padding:6px 14px 8px;align-content:stretch}
.six>div{display:flex;flex-direction:column;justify-content:center}
.six .pn{margin-bottom:5px}
.six .pv{font:500 12px/1 ui-monospace,SFMono-Regular,Menlo,monospace;color:#f0f1f3;
  display:block;margin-bottom:7px}
.six .pv s{text-decoration:none;font-size:9px;color:#8b8d93;margin-left:1px}
"""

SPK = ('<svg viewBox="0 0 16 16" width="15" height="15" aria-hidden="true">'
       '<path d="M2.6 6.1h2.3L8 3.3v9.4L4.9 9.9H2.6z" fill="none" stroke="currentColor" '
       'stroke-width="1.15" stroke-linejoin="round"/>'
       '<path d="M10.7 5.7a3.5 3.5 0 0 1 0 4.6" fill="none" stroke="currentColor" '
       'stroke-width="1.15" stroke-linecap="round"/></svg>')
SNO = ('<svg viewBox="0 0 16 16" width="15" height="15" aria-hidden="true">'
       '<g stroke="currentColor" stroke-width="1.15" stroke-linecap="round" fill="none">'
       '<path d="M8 2.4v11.2"/><path d="M3.15 5.2l9.7 5.6"/><path d="M12.85 5.2L3.15 10.8"/>'
       '</g></svg>')


def bars(rainbow=False):
    out = []
    n = len(STATIC)
    for i, v in enumerate(STATIC):
        h = round(v * PH)
        c = RAINBOW[min(len(RAINBOW) - 1, i * len(RAINBOW) // n)] if rainbow else None
        sty = (' style="--c:%s"' % c) if c else ''
        out.append('<div class="band"%s><div class="stack" style="height:%dpx">'
                   '<div class="fill"></div></div></div>' % (sty, h))
    return ''.join(out)


def lines():
    return ''.join('<div><div class="blvl"></div></div>' for _ in STATIC)


def panel(rgb, rainbow=False):
    return """
  <div class="panel" style="--c:%s">
    <div class="bloom"></div>
    <div class="vig"></div>
    <div class="inner">
      <div class="halo"></div>
      <div class="topbar">
        <span class="tb-name">VOCODER</span>
        <span class="tb-preset">Preset <i>▾</i></span>
        <span class="tb-right">
          <span class="tbtn">ALGO</span><span class="tbtn">A/B</span><span class="tbtn">设置</span>
        </span>
      </div>
      <div class="gl" style="background:linear-gradient(90deg,transparent,rgba(255,255,255,.10) 32%%,rgba(255,255,255,.10) 68%%,transparent)"></div>

      <div class="stage">
        <div class="glowlayer"></div>
        <div class="bands">%s</div>
        <div class="base"></div>
        <div class="lvls">%s</div>
      </div>
      <div class="gl" style="background:linear-gradient(90deg,transparent,rgba(255,255,255,.16) 32%%,rgba(255,255,255,.16) 68%%,transparent)"></div>

      <div class="row1">
        <div class="cell"><p class="ck">Bands</p><p class="cv">20</p></div>
        <div class="cell"><p class="ck">Range</p><p class="cv">80 / 12k <em>Hz</em></p></div>
        <div class="cell"><p class="ck">Band Width</p><p class="cv">100 <em>%%</em></p></div>
        <div class="cell"><p class="ck">Gate</p><p class="cv">−42 <em>dB</em></p></div>
        <div class="cell"><p class="ck">Output</p><p class="cv">0.0 <em>dB</em></p></div>
        <div class="cell"><p class="ck">Mode</p><span class="seg"><b class="on">现代</b><i>复古</i></span></div>
        <div class="cell"><span class="icorow"><span class="ic">%s</span><span class="ic">%s</span></span></div>
      </div>
      <div class="gl" style="background:linear-gradient(90deg,transparent,rgba(255,255,255,.16) 32%%,rgba(255,255,255,.16) 68%%,transparent)"></div>

      <div class="mods">
        <div class="mod">
          <p class="mtitle">Carrier</p>
          <span class="ic mod-ic">%s</span>
          <div class="selrow"><div class="sel"><i>▼</i></div><span class="tgl">Enhance</span></div>
          <div class="divl"></div>
        </div>
        <div class="vl"></div>
        <div class="mod">
          <p class="mtitle">Modulation</p>
          <span class="ic mod-ic">%s</span>
          <div class="selrow"><div class="sel"><i>▼</i></div></div>
          <div class="divl"></div>
          <div class="mrow">
            <div class="hilo">
              <div><p class="hi"><span>低切</span><b>80<s>Hz</s></b></p><div class="bar"><i style="width:22%%"></i></div></div>
              <div><p class="hi"><span>高切</span><b>12k<s>Hz</s></b></p><div class="bar"><i style="width:78%%"></i></div></div>
            </div>
            <div class="fader"><span class="pn">Trim</span><div class="ftrack"><i></i></div><span class="fv">−2.5</span></div>
          </div>
        </div>
        <div class="vl"></div>
        <div class="six">
          <div><p class="pn">Tilt</p><span class="pv">0.0<s>dB</s></span><div class="bar"><i style="width:50%%"></i></div></div>
          <div><p class="pn">Depth</p><span class="pv">100<s>%%</s></span><div class="bar"><i style="width:100%%"></i></div></div>
          <div><p class="pn">Formant</p><span class="pv">0.0<s>st</s></span><div class="bar"><i style="width:50%%"></i></div></div>
          <div><p class="pn">Attack</p><span class="pv">6.0<s>ms</s></span><div class="bar"><i style="width:14%%"></i></div></div>
          <div><p class="pn">Release</p><span class="pv">180<s>ms</s></span><div class="bar"><i style="width:60%%"></i></div></div>
          <div><p class="pn">Mix</p><span class="pv">100<s>%%</s></span><div class="bar"><i style="width:100%%"></i></div></div>
        </div>
      </div>
    </div>
  </div>""" % (rgb, bars(rainbow), lines(), SNO, SPK, SPK, SPK)


def main():
    cards = []
    for s in SCHEMES:
        en, cn, rgb = s[0], s[1], s[2]
        rainbow = len(s) > 3 and s[3]
        sw = ('linear-gradient(90deg,' + ','.join('rgb(%s)' % c for c in RAINBOW) + ')'
              if rainbow else 'rgb(%s)' % rgb)
        cards.append(
            '<div class="card">'
            '<p class="tag"><i class="dot" style="background:%s"></i>'
            '<b>%s</b><s>%s</s></p>'
            '<div class="frame">%s</div>'
            '</div>' % (sw, en.upper(), cn, panel(rgb, rainbow)))

    html = ('<!DOCTYPE html>\n<html lang="zh-CN">\n<head>\n<meta charset="utf-8">\n'
            '<title>VOCODER · 配色对照</title>\n<style>%s</style>\n</head>\n<body>\n'
            '<div class="page">\n<h1>VOCODER · 配色对照</h1>\n'
            '<p class="sub">同一套布局与亮度关系，只换主色。柱子、辉光、细条、激活态同步走这个色。</p>\n'
            '<div class="grid">%s</div>\n</div>\n</body>\n</html>\n'
            % (CSS, ''.join(cards)))

    with open(OUT, 'w', encoding='utf-8') as f:
        f.write(html)
    print('written', OUT, len(html))


if __name__ == '__main__':
    main()
