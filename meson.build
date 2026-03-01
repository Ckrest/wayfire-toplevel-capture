project(
    'wayfire-toplevel-capture',
    'cpp',
    version: '0.1',
    default_options: [
        'cpp_std=c++17',
        'warning_level=2',
        'werror=false',
    ],
)

wayfire = dependency('wayfire')
wlroots = dependency('wlroots')
wfconfig = dependency('wf-config')
wayland_protos = dependency('wayland-protocols')
wayland_scanner = find_program('wayland-scanner')

add_project_arguments(['-DWLR_USE_UNSTABLE'], language: ['cpp'])

install_dir = wayfire.get_variable(pkgconfig: 'plugindir')
metadata_dir = wayfire.get_variable(pkgconfig: 'metadatadir')

# Generate protocol header from wayland-protocols staging XML
protos_dir = wayland_protos.get_variable(pkgconfig: 'pkgdatadir')
ext_capture_xml = protos_dir / 'staging' / 'ext-image-capture-source' / 'ext-image-capture-source-v1.xml'

ext_capture_header = custom_target(
    'ext-image-capture-source-v1-protocol',
    input: ext_capture_xml,
    output: 'ext-image-capture-source-v1-protocol.h',
    command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'],
)

# Plugin shared library
shared_module(
    'ext-toplevel-image-capture',
    'ext-toplevel-image-capture.cpp',
    ext_capture_header,
    dependencies: [wayfire, wlroots, wfconfig],
    install: true,
    install_dir: install_dir,
)

# Plugin metadata
install_data(
    'ext-toplevel-image-capture.xml',
    install_dir: metadata_dir,
)
