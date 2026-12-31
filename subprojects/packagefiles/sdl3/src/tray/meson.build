if host_machine.system() == 'windows'
  subdir('windows')
elif host_machine.system() == 'darwin'
  subdir('dummy')
else
  subdir('unix')
endif

sources += files('SDL_tray_utils.c')
