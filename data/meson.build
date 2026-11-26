conf = configuration_data()
conf.set('bindir', get_option('prefix') / get_option('bindir'))

desktop_file = configure_file(
  input: 'io.github.suveng.todo.desktop.in',
  output: 'io.github.suveng.todo.desktop',
  configuration: conf,
)

install_data(desktop_file, install_dir: get_option('datadir') / 'applications')
install_data('io.github.suveng.todo.metainfo.xml',
  install_dir: get_option('datadir') / 'metainfo')
install_data('icons/hicolor/scalable/apps/io.github.suveng.todo.svg',
  install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
