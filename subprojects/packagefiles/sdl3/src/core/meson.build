if host_machine.system() == 'windows'
  subdir('windows')
elif host_machine.system() == 'darwin'
  subdir('unix')
  subdir('macos')
else
  subdir('unix')
  subdir('linux')
endif

sources += files(
  'SDL_automation.c',
  'SDL_core_unsupported.c',
  'SDL_flightrecorder.c',
  'SDL_sandbox.c',
  'SDL_xray.c',
)
