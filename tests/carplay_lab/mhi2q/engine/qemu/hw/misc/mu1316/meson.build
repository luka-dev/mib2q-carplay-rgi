if host_os == 'darwin'
  opengl = [dependency('appleframeworks', modules: 'OpenGL')]
  gl_c_args = ['-DGL_SILENCE_DEPRECATION']
else
  opengl = [dependency('gl'), dependency('egl')]
  gl_c_args = []
endif
vdec = [dependency('libavcodec'), dependency('libavutil'), dependency('libswscale')]
renderer = static_library('mu1316-renderer',
  files('backend_gl.c', 'decoder.c', 'gl2_dispatch.c', 'glpass_gpu_device_gl.c', 'server_shm.c', 'vdec.c'),
  c_args: gl_c_args,
  dependencies: [opengl, vdec],
)
mu1316_renderer = declare_dependency(link_with: renderer, dependencies: [opengl, vdec])
