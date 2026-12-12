project('wayfire-plugins-pico-inputcapture', ['c', 'cpp'],
  version: '0.1.0', default_options: ['cpp_std=c++23', 'b_lundef=false'])

wayfire = dependency('wayfire')
wayland_server = dependency('wayland-server')
scanner = find_program('wayland-scanner')
protocol = 'pico-input-capture-v1.xml'
protocol_header = custom_target('protocol-server-header',
  input: protocol, output: 'pico-input-capture-v1-server-protocol.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
protocol_code = custom_target('protocol-private-code',
  input: protocol, output: 'pico-input-capture-v1-protocol.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

shared_module('pico-inputcapture', 'pico-inputcapture.cpp', protocol_header, protocol_code,
  dependencies: [wayfire, wayland_server],
  install_dir: get_option('libdir') / 'wayfire', install: true)
