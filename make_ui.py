#!/usr/bin/env python3
"""Writes ui/dongle.slint from MicroShock's ui/mapper.slint: its look (Theme), the widgets the dongle window uses, and
the dongle window itself, so this program looks and works like MicroShock's dongle window without MicroShock's file
being changed. Each piece is copied by name; this stops instead of guessing if one isn't found.

Usage: python -I make_ui.py [path to MicroShock's JoyShockMapper folder]
"""
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
def find_microshock():
    """MicroShock's JoyShockMapper folder: the newest one in a folder next to this one"""
    import glob
    found = glob.glob(os.path.join(HERE, '..', '*', 'JoyShockMapper', 'ui', 'mapper.slint'))
    if not found:
        raise SystemExit("give the path of MicroShock's JoyShockMapper folder")
    return os.path.dirname(os.path.dirname(max(found, key=os.path.getmtime)))


SRC = sys.argv[1] if len(sys.argv) > 1 else find_microshock()
MAPPER = os.path.join(SRC, 'ui', 'mapper.slint')
OUT = os.path.join(HERE, 'ui', 'dongle.slint')

lines = open(MAPPER, encoding='utf-8').read().replace('\r\n', '\n').split('\n')
TOP = re.compile(r'^(export )?(component|global|struct) ([A-Za-z]+)\b')


def block(kind, name):
    """A top-level declaration, from its line to the line before the next one (comments just above it come along)."""
    start = None
    for i, line in enumerate(lines):
        m = TOP.match(line)
        if m and m.group(2) == kind and m.group(3) == name:
            start = i
            break
    if start is None:
        raise SystemExit(f'{kind} {name} not found in {MAPPER}')
    end = len(lines)
    for j in range(start + 1, len(lines)):
        if TOP.match(lines[j]):
            end = j
            break
    # Trailing comments belong to the next declaration
    while end > start + 1 and (lines[end - 1].startswith('//') or not lines[end - 1].strip()):
        end -= 1
    text = '\n'.join(lines[start:end])
    # Everything here is exported, so the window below can use it
    return text if text.startswith('export ') else 'export ' + text


def dialog_body():
    """The dongle popup's box: from its first Rectangle to the end of the Dialog."""
    start = next(i for i, l in enumerate(lines) if l.strip() == 'if root.dongle-open: Dialog {')
    indent = len(lines[start]) - len(lines[start].lstrip())
    end = next(j for j in range(start + 1, len(lines)) if lines[j] == ' ' * indent + '}')
    body = lines[start + 1:end]
    box = next(i for i, l in enumerate(body) if l.strip() == 'Rectangle {')
    return body[box:]


body = dialog_body()
text = '\n'.join(body)
# The box fills the window instead of floating in the middle of MicroShock's
text = text.replace('            TouchArea { }\n', '')
text = re.sub(r'\n( +)x: \(parent\.width - self\.width\) / 2;\n +y: \(parent\.height - self\.height\) / 2;\n +width: min\(580px, root\.width - 16px\);',
              r'\n\1x: 0;\n\1y: 0;\n\1width: root.width;', text, count=1)
text = re.sub(r'\n +// The buttons sit at the bottom.*?\n +height: min\(root\.height - 16px, 760px\);',
              '\n            height: root.height;', text, count=1, flags=re.S)
text = text.replace('border-radius: Theme.radius;\n            drop-shadow-blur: 24px;\n            drop-shadow-color: Theme.shadow;\n', '', 1)
# Words that are about MicroShock's plug-in
text = text.replace('clicked => { root.dongle-open = false; }', 'clicked => { root.close(); }')
text = text.replace('"Start the dongles with MicroShock"', '"Start the dongles with this program"')
text = text.replace('Agyro, DualSense, DualSense Edge and Switch 2 controllers', 'DualSense, DualSense Edge and Switch 2 controllers')
# The PC's own Bluetooth isn't here: the dropdown is the dongles only, so index 0 is a dongle
text = text.replace('root.dongle-found || root.dongle-adapter-index == 0', 'root.dongle-found')
text = text.replace('(root.dongle-adapter-index == 0 ? "Turn off" : "Stop")', '"Stop"')
text = text.replace('(root.dongle-adapter-index == 0 ? "Turn on" : "Start")', '"Start"')
text = text.replace('if root.dongle-adapter-index > 0: Button {', 'if root.dongle-adapters.length > 0: Button {')
# The helper sits next to this program: no button to choose it. Settings takes its place.
choose = re.compile(r'Button \{\n +text: "Choose JoyShockMapper-dongle\.exe\.\.\.";\n +clicked => \{ root\.dongle-browse\(\); \}\n +\}')
if not choose.search(text):
    raise SystemExit('the dongle window looks different from what this script expects')
text = choose.sub('Button {\n                    text: "Settings";\n                    clicked => { root.settings-open = true; }\n                }\n                Button {\n                    text: "About";\n                    clicked => { root.about-open = true; }\n                }', text, count=1)
# Easier to read: the small detail lines a little stronger than MicroShock's popup has them
text = text.replace('color: Theme.text.transparentize(0.35);', 'color: Theme.text.transparentize(0.15);')
if 'root.about-open = true' not in text or 'root.settings-open = true' not in text or 'root.close()' not in text:
    raise SystemExit('the dongle window looks different from what this script expects')

# The tooltip MicroShock draws over everything, for the "?" icons
tip_start = next(i for i, l in enumerate(lines) if l.strip() == 'if HelpTip.text != "": Rectangle {')
indent = len(lines[tip_start]) - len(lines[tip_start].lstrip())
tip_end = next(j for j in range(tip_start + 1, len(lines)) if lines[j] == ' ' * indent + '}')
tip = '\n'.join(lines[tip_start:tip_end + 1])

# The window's properties, as MicroShock's MainWindow declares them
props, seen = [], set()
for l in lines:
    s = l.strip()
    m = re.match(r'^(?:(?:in|out|in-out) property <[^>]+>|callback) (dongle-[a-z-]+)', s)
    if m and m.group(1) not in seen:
        seen.add(m.group(1))
        props.append(s)
props = [p for p in props if 'dongle-shown' not in p and 'dongle-open' not in p and 'dongle-clicked' not in p and 'dongle-toggled' not in p]

pieces = [block('struct', 'DongleDevice'), block('struct', 'BluetoothAdapterRow'),
          block('global', 'ScrollBars'), block('global', 'Theme'), block('global', 'HelpTip'), block('global', 'DragPointer'),
          block('component', 'Sheen'), block('component', 'RingShadow'), block('component', 'FlatShine'), block('component', 'Surface'),
          block('component', 'HelpIcon'), block('component', 'FoldArrow'), block('component', 'CheckBox'), block('component', 'Button'),
          block('component', 'ComboBox'), block('component', 'CreditLink')]

out = ['// Generated by make_ui.py from MicroShock\'s ui/mapper.slint: edit that, or this script, and run it again.',
       'import { ScrollView, Palette, AboutSlint } from "std-widgets.slint";',
       'export struct InfoRow { label: string, value: string }',
       'import "fonts/GeistMono-Variable.ttf";',
       '']
for p in pieces:
    out += [p, '']
out += ['export component DongleWindow inherits Window {',
        '    title: "MicroShock Dongle";',
        '    preferred-width: 580px;',
        '    preferred-height: 760px;',
        '    min-width: 420px;',
        '    min-height: 360px;',
        '    background: Theme.dialog-bg;',
        '    default-font-family: "Geist Mono";',
        '    callback close();',
        '    in property <string> version;',
        '    // MicroShock\'s look, read from its settings: retro colours, dark. Set at the start too, as MicroShock does:',
        '    // left alone, the widgets take Windows\' own light or dark text, which is white on a light window in dark mode.',
        '    in property <bool> look-retro;',
        '    in property <bool> look-dark;',
        '    init => {',
        '        Theme.retro = self.look-retro;',
        '        Theme.dark = self.look-dark;',
        '        Palette.color-scheme = self.look-dark ? ColorScheme.dark : ColorScheme.light;',
        '    }',
        '    changed look-retro => { Theme.retro = self.look-retro; }',
        '    changed look-dark => {',
        '        Theme.dark = self.look-dark;',
        '        Palette.color-scheme = self.look-dark ? ColorScheme.dark : ColorScheme.light;',
        '    }']
out += ['    // This program\'s own settings, in a panel over the window',
        '    icon: @image-url("icon.png");',
        '    in-out property <bool> settings-open;',
        '    in-out property <bool> pref-start-windows;',
        '    in-out property <bool> pref-start-minimized;',
        '    in-out property <bool> pref-close-tray;',
        '    callback pref-toggled(string, bool);',
        '    in-out property <bool> pref-virtual-pads;',
        '    in property <string> virtual-status;',
        '    in-out property <bool> about-open;',
        '    in-out property <int> about-tab;',
        '    in property <[InfoRow]> about-info;',
        '    callback open-url(string);']
out += ['    ' + p for p in props]
SETTINGS = r'''    if root.settings-open: Rectangle {
        background: #00000060;
        TouchArea { clicked => { root.settings-open = false; } }
        Rectangle {
            x: (parent.width - self.width) / 2;
            y: (parent.height - self.height) / 2;
            width: min(400px, root.width - 32px);
            height: settings-layout.preferred-height;
            background: Theme.dialog-bg;
            border-radius: Theme.radius;
            drop-shadow-blur: 24px;
            drop-shadow-color: Theme.shadow;
            TouchArea { }
            settings-layout := VerticalLayout {
                padding: 18px;
                spacing: 10px;
                Text {
                    text: "Settings";
                    font-size: Theme.text-scale * 18px;
                    font-weight: 700;
                }
                CheckBox {
                    text: "Start with Windows";
                    checked <=> root.pref-start-windows;
                    toggled => { root.pref-toggled("start_windows", self.checked); }
                }
                CheckBox {
                    text: "Start minimized";
                    checked <=> root.pref-start-minimized;
                    toggled => { root.pref-toggled("start_minimized", self.checked); }
                }
                CheckBox {
                    text: "Close to the tray (keeps the dongles running)";
                    checked <=> root.pref-close-tray;
                    toggled => { root.pref-toggled("close_to_tray", self.checked); }
                }
                CheckBox {
                    text: "Show controllers to Windows and games";
                    checked <=> root.pref-virtual-pads;
                    toggled => { root.pref-toggled("virtual_pads", self.checked); }
                }
                Text {
                    text: "A DualSense or Edge, Joy-Con or Pro Controller on a dongle shows up as that controller on USB (needs usbip-win2). " + root.virtual-status;
                    wrap: word-wrap;
                    font-size: Theme.text-scale * 12px;
                    color: Theme.text.transparentize(0.15);
                }
                HorizontalLayout {
                    alignment: end;
                    Button {
                        text: "Close";
                        clicked => { root.settings-open = false; }
                    }
                }
            }
        }
    }'''
# About: what it does, credits, this copy's info, the licence, in tabs (ui/about.slint.part)
ABOUT = open(os.path.join(HERE, 'ui', 'about.slint.part'), encoding='utf-8').read().rstrip('\n')
out += [text, SETTINGS, ABOUT, tip, '}', '']
os.makedirs(os.path.join(HERE, 'ui', 'fonts'), exist_ok=True)
for name in ('GeistMono-Variable.ttf', 'OFL.txt'):
    shutil.copyfile(os.path.join(SRC, 'ui', 'fonts', name), os.path.join(HERE, 'ui', 'fonts', name))
open(OUT, 'w', encoding='utf-8', newline='\n').write('\n'.join(out))
print('wrote', OUT)
