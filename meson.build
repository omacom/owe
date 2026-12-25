project('owe', 'c',
  version : '0.2.22',
  license : 'MIT',
  default_options : [
    'c_std=gnu11',
    'warning_level=2',
    'werror=false',
  ])

cc = meson.get_compiler('c')

add_project_arguments('-D_GNU_SOURCE', language : 'c')

wayland_client = dependency('wayland-client')
wayland_egl = dependency('wayland-egl')
egl_dep = dependency('egl')
gles_dep = dependency('glesv2')
gl_dep = dependency('gl', required : true)
epoxy_dep = dependency('epoxy')
mpv_dep = dependency('mpv', version : '>= 0.35')
avformat_dep = dependency('libavformat')
avcodec_dep = dependency('libavcodec')
avutil_dep = dependency('libavutil')
swscale_dep = dependency('libswscale')
libsystemd_dep = dependency('libsystemd')
threads_dep = dependency('threads')
# fmod in the renderer; glibc keeps it in libm, which some linkers want named.
m_dep = cc.find_library('m', required : false)

wayland_scanner = find_program('wayland-scanner')
wayland_protos = dependency('wayland-protocols', required : false)

layer_shell_xml = files('protocols/wlr-layer-shell-unstable-v1.xml')
xdg_shell_xml = files('protocols/xdg-shell.xml')
viewporter_xml = files('protocols/viewporter.xml')
fractional_scale_xml = files('protocols/fractional-scale-v1.xml')
color_management_xml = files('protocols/color-management-v1.xml')

xdg_shell_c = custom_target('xdg-shell-code',
  input : xdg_shell_xml,
  output : 'xdg-shell-protocol.c',
  command : [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

viewporter_client_h = custom_target('viewporter-client-header',
  input : viewporter_xml,
  output : 'viewporter-client-protocol.h',
  command : [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])

viewporter_c = custom_target('viewporter-code',
  input : viewporter_xml,
  output : 'viewporter-protocol.c',
  command : [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

fractional_scale_client_h = custom_target('fractional-scale-client-header',
  input : fractional_scale_xml,
  output : 'fractional-scale-v1-client-protocol.h',
  command : [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])

fractional_scale_c = custom_target('fractional-scale-code',
  input : fractional_scale_xml,
  output : 'fractional-scale-v1-protocol.c',
  command : [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

color_management_client_h = custom_target('color-management-client-header',
  input : color_management_xml,
  output : 'color-management-v1-client-protocol.h',
  command : [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])

color_management_c = custom_target('color-management-code',
  input : color_management_xml,
  output : 'color-management-v1-protocol.c',
  command : [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

layer_shell_client_h = custom_target('layer-shell-client-header',
  input : layer_shell_xml,
  output : 'wlr-layer-shell-unstable-v1-client-protocol.h',
  command : [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])

layer_shell_c = custom_target('layer-shell-code',
  input : layer_shell_xml,
  output : 'wlr-layer-shell-unstable-v1-protocol.c',
  command : [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

yyjson_sources = files('third_party/yyjson/yyjson.c')
yyjson_inc = include_directories('third_party/yyjson')

common_sources = files(
  'src/common/log.c',
  'src/common/xdg.c',
  'src/common/strutil.c',
  'src/common/config.c',
  'src/common/common_ipc.c',
  'src/common/json.c',
  'src/common/display_state.c',
  'src/common/owe_spawn.c',
)

common_inc = include_directories('src/common')

subdir('src/render')
subdir('src/daemon')
subdir('src/cli')
subdir('test')
