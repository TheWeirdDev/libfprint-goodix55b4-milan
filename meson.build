# Unit-test harness only. The driver itself is built inside a libfprint
# tree (scripts/integrate.py); this project compiles the same sources
# (driver/goodix55b4/meson.build) into a static library and links the tests
# in tests/ against it and a libfprint build for the few libfprint symbols
# they need. Use scripts/run-tests.sh rather than calling meson directly.
project('goodix55b4-tests', 'c',
  default_options: ['c_std=gnu11', 'warning_level=2', 'werror=false'])

cc = meson.get_compiler('c')
lf_src = get_option('libfprint_src')
lf_build = get_option('libfprint_build')
if lf_src == '' or lf_build == ''
  error('set -Dlibfprint_src and -Dlibfprint_build (see scripts/run-tests.sh)')
endif

# What the driver's meson.build expects from libfprint's.
drivers = ['goodix55b4']
optional_deps = []
subdir('driver/goodix55b4')

deps = [
  dependency('glib-2.0'),
  dependency('gio-2.0'),
  dependency('gusb'),
  dependency('openssl'),
  dependency('libdeflate'),
  cc.find_library('fprint-2', dirs: lf_build / 'libfprint'),
]
# Plain -I: the libfprint tree may live inside this one (.build/), where
# meson refuses absolute include_directories().
lf_inc = ['-I' + lf_src / 'libfprint', '-I' + lf_build / 'libfprint']
add_project_arguments('-Wno-unused-parameter', '-Wno-sign-compare',
                      '-Wno-missing-field-initializers', language: 'c')

driver = static_library('goodix55b4',
  goodix55b4_sources,
  c_args: goodix55b4_cflags + lf_inc,
  dependencies: deps,
)

asan_options = 'detect_leaks=1:abort_on_error=1'
test_env = environment()
test_env.set('ASAN_OPTIONS', asan_options)
test_env.set('UBSAN_OPTIONS', 'print_stacktrace=1:halt_on_error=1')
# The engine suite simulates out-of-memory with an impossible allocation,
# which must return NULL rather than abort.
oom_test_env = environment()
oom_test_env.set('ASAN_OPTIONS', asan_options + ':allocator_may_return_null=1')
oom_test_env.set('UBSAN_OPTIONS', 'print_stacktrace=1:halt_on_error=1')
# Real frames are personal data and stay outside the repository.
dataset = get_option('dataset')
if dataset != ''
  test_env.set('GOODIX55B4_DATASET', dataset)
endif

foreach t : ['goodixtls', 'goodixtls-debug', 'goodix-proto', 'goodix55b4-calib',
             'goodix55b4-baseline', 'goodix55b4-firmware', 'goodix55b4-secrets',
             'goodix55b4-outcome',
             'goodix55b4-state', 'goodix55b4-study', 'goodix55b4-writer',
             'goodix55b4-dataset', 'goodix55b4-milan-match',
             'goodix55b4-milan-engine']
  exe = executable('test-' + t, 'tests/test-' + t + '.c',
    c_args: goodix55b4_cflags + lf_inc + ['-Werror'],
    link_with: driver,
    dependencies: deps,
    build_rpath: lf_build / 'libfprint',
  )
  # The dataset suite runs the engine on real frames: slow under ASan.
  test(t, exe, env: t == 'goodix55b4-milan-engine' ? oom_test_env : test_env,
       protocol: 'tap',
       timeout: t == 'goodix55b4-dataset' ? 1800 : 30)
endforeach

# The command wrappers alone, against a recording goodix_send_protocol()
# and stub adapters defined in the test (so not linked with the driver).
exe = executable('test-goodix-cmd',
  'tests/test-goodix-cmd.c', 'driver/goodix55b4/goodix_cmd.c',
  c_args: goodix55b4_cflags + lf_inc + ['-Werror'],
  dependencies: deps,
  build_rpath: lf_build / 'libfprint',
)
test('goodix-cmd', exe, env: test_env, protocol: 'tap', timeout: 30)

# The scan state machine under cancellation: goodix55b4.c from the driver
# library on a real FpDevice, with the protocol layer stubbed in the test
# (which keeps goodix.c and goodix_cmd.c out of the link). Needs libfprint's
# driver-side API, which the shared library does not export.
exe = executable('test-goodix55b4-cancel', 'tests/test-goodix55b4-cancel.c',
  c_args: goodix55b4_cflags + lf_inc + ['-Werror'],
  link_with: driver,
  dependencies: [
    cc.find_library('fprint-private', dirs: lf_build / 'libfprint', static: true),
    cc.find_library('nbis', dirs: lf_build / 'libfprint', static: true),
    dependency('gmodule-2.0'),
    cc.find_library('m'),
  ] + deps,
  build_rpath: lf_build / 'libfprint',
)
test('goodix55b4-cancel', exe, env: test_env, protocol: 'tap', timeout: 30)

# The whole driver from open to close, against a simulated sensor: the test
# program defines the GUsb calls itself (tests/goodix55b4-sim.c), so USB
# framing, TLS, image decryption, finger detection and matching all run for
# real. Some tests wait for a 1 s command timeout.
exe = executable('test-goodix55b4-sim',
  'tests/test-goodix55b4-sim.c', 'tests/goodix55b4-sim.c',
  c_args: goodix55b4_cflags + lf_inc + ['-Werror'],
  link_with: driver,
  dependencies: [
    cc.find_library('fprint-private', dirs: lf_build / 'libfprint', static: true),
    cc.find_library('nbis', dirs: lf_build / 'libfprint', static: true),
    dependency('gmodule-2.0'),
    cc.find_library('m'),
  ] + deps,
  build_rpath: lf_build / 'libfprint',
)
test('goodix55b4-sim', exe, env: test_env, protocol: 'tap', timeout: 120)

# Python tools and scripts (no libfprint symbols needed). test_integrate.py
# edits the pinned libfprint release's files, read from the git checkout.
python = find_program('python3')
test('probe-55x4', python,
  args: ['-I', files('tests/test_probe_55x4.py')], timeout: 30)
integrate_env = environment()
integrate_env.set('LIBFPRINT_SRC', lf_src)
test('integrate', python,
  args: ['-I', files('tests/test_integrate.py')], env: integrate_env,
  timeout: 60)

# Which driver a USB ID binds to, under umockdev with the sysfs record of a
# real 27c6:55a4 (tests/test_usb_ids.py). Skipped without umockdev-run.
enum = executable('goodix55b4-enum', 'tests/goodix55b4-enum.c',
  c_args: lf_inc,
  dependencies: deps,
  build_rpath: lf_build / 'libfprint',
)
test('usb-ids', python,
  args: ['-I', files('tests/test_usb_ids.py'), enum], env: test_env,
  timeout: 120)
