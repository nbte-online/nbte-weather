"""Switch apps/weather to a pad widget: padwidget.py <widgetName> <cells> <key:type>..."""
import re, sys
widget, cells, cols = sys.argv[1], sys.argv[2], sys.argv[3:]
p = 'res/make_db.py'; s = open(p).read()
if 'COVER_BASE' not in s:
    s = s.replace('ICON_BASE = 56010', 'ICON_SIZE = (240, 170)      # transparent condition icon for widgets without a cover box\n'
                  'COVER_BASE = 56030          # opaque cover picture of icons.KINDS[i] for the Ent_Pad cover box (src/wx_core.h WX_COVER_BASE)\nICON_BASE = 56010')
    s = s.replace('            z.writestr("%d.png" % (ICON_BASE + i), cover_png(kind))',
                  '            z.writestr("%d.png" % (ICON_BASE + i), icon_png(kind, *ICON_SIZE))\n'
                  '            z.writestr("%d.png" % (COVER_BASE + i), cover_png(kind))')
    open(p, 'w').write(s)
p = 'src/wx_core.h'; s = open(p).read()
if 'WX_COVER_BASE' not in s:
    s = s.replace('#define WX_ICON_BASE 56010', '#define WX_ICON_BASE 56010\n#define WX_COVER_BASE 56030  /* opaque cover variant of the same icon (res/make_db.py COVER_BASE) */')
    open(p, 'w').write(s)
p = 'src/weather_app.cpp'; s = open(p).read()
old = '''            if (!strcmp(cell, "@icon")) {          /* ImageDB id of the condition picture (res/make_db.py ICON_BASE) */
                char icon[24];
                wx_kv_get(current, "icon", icon, sizeof icon);
                v.m_obj = new bmw::Variant::ObjectContainer<bmw::ImageID>(
                    bmw::ImageID(WX_ICON_BASE + (unsigned)wx_icon_index(icon)));'''
if old in s:
    s = s.replace(old, '''            if (!strcmp(cell, "@icon") || !strcmp(cell, "@cover")) {   /* ImageDB id of the condition picture */
                char icon[24];
                wx_kv_get(current, "icon", icon, sizeof icon);
                const unsigned base = cell[1] == 'c' ? WX_COVER_BASE : WX_ICON_BASE;
                v.m_obj = new bmw::Variant::ObjectContainer<bmw::ImageID>(
                    bmw::ImageID(base + (unsigned)wx_icon_index(icon)));''')
s = re.sub(r'const char\* const kDefaultPadCells = .*;', 'const char* const kDefaultPadCells = "%s";' % cells, s)
open(p, 'w').write(s)
p = 'res/Weather.xml'; s = open(p).read()
s = re.sub(r'(<pad id="950"[^>]*?)( widgetName="[^"]*")?( model=)', r'\1 widgetName="%s"\3' % widget, s)
start, end = s.index('        <columns>'), s.index('        </columns>')
lines = []
for c in cols:
    k, t = c.split(':')
    lines.append('          <column key="%s" targetType="%s"%s />' % (k, t, ' defaultValue="2"' if t == 'String' else ''))
s = s[:start] + '        <columns>\n' + '\n'.join(lines) + '\n' + s[end:]
open(p, 'w').write(s)
