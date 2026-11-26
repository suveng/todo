project('todo', 'c',
  version: '0.1.0',
  license: 'GPL-3.0-or-later',
  meson_version: '>= 0.62',
  default_options: ['warning_level=2', 'c_std=gnu11', 'buildtype=release',
                    'optimization=3', 'b_lto=true'])

cc = meson.get_compiler('c')
glib = dependency('glib-2.0', version: '>= 2.72')
gtk = dependency('gtk4', version: '>= 4.12')
math = cc.find_library('m', required: false)

link_args = ['-Wl,--gc-sections', '-Wl,-O1', '-Wl,--as-needed']
c_args = ['-ffunction-sections', '-fdata-sections', '-Wno-unused-parameter']

# CLI + MCP：不链接 GTK（启动 2~3 ms）
executable('todo', files('src/main.c', 'src/store.c', 'src/mcp.c'),
  dependencies: [glib, math], install: true, c_args: c_args, link_args: link_args)

# GUI：独立二进制，只有它链接 GTK4
cairo = dependency('cairo')
executable('todo-gui', files('src/ui.c', 'src/store.c', 'src/tray.c'),
  dependencies: [gtk, glib, cairo, math], install: true, c_args: c_args, link_args: link_args)

subdir('data')
