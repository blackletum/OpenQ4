if host_machine.system() == 'windows'
  subdir('d3d12')
  subdir('vulkan')
elif host_machine.system() == 'darwin'
  subdir('metal')
  subdir('vulkan')
else
  subdir('vulkan')
endif

subdir('xr')

sources += files(
  'SDL_gpu.c',
  'SDL_gpu_hotreload.c',
  'SDL_gpu_io.c',
  'SDL_gpu_tier2.c',
)
