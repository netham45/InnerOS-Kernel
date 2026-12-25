"""Runs in the guest: what KWin does with its query buffers at login. 64 times: two short command streams, then a new query (a new 16-byte buffer, its
pages, its attach) and the stream that names it. When a stream overtook the attach, gpud skipped the query ("Illegal resource") and its result never
comes; KWin waited for one for ever. Prints how many of the 64 have no result 10 s after everything ran."""
import ctypes
import time

egl, gl = ctypes.CDLL('libEGL.so.1'), ctypes.CDLL('libGLESv2.so.2')
P, U = ctypes.c_void_p, ctypes.c_uint32
for name, result, arguments in (('eglGetDisplay', P, [P]), ('eglInitialize', U, [P, P, P]), ('eglBindAPI', U, [U]), ('eglChooseConfig', U, [P, P, P, U, P]),
                                ('eglCreateContext', P, [P, P, P, P]), ('eglMakeCurrent', U, [P, P, P, P]), ('eglDestroyContext', U, [P, P])):
    f = getattr(egl, name)
    f.restype, f.argtypes = result, arguments
gl.glClearColor.argtypes = [ctypes.c_float] * 4
gl.glGetString.restype = ctypes.c_char_p
gl.glGetQueryObjectuiv.argtypes = [U, U, P]


def ints(*values):
    return (ctypes.c_int32 * len(values))(*values)


def context():
    c = egl.eglCreateContext(display, config, None, ints(0x3098, 3, 0x3038))                  # EGL_CONTEXT_CLIENT_VERSION
    assert c and egl.eglMakeCurrent(display, None, None, c)
    texture, target = U(), U()
    gl.glGenTextures(1, ctypes.byref(texture))
    gl.glBindTexture(0x0DE1, texture)
    gl.glTexStorage2D(0x0DE1, 1, 0x8058, 64, 64)                                                # GL_RGBA8
    gl.glGenFramebuffers(1, ctypes.byref(target))
    gl.glBindFramebuffer(0x8D40, target)
    gl.glFramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, texture, 0)
    assert gl.glCheckFramebufferStatus(0x8D40) == 0x8CD5
    return c


def stream(shade):
    gl.glClearColor(shade, 0.0, 0.0, 1.0)
    gl.glClear(0x4000)
    gl.glFlush()


display = egl.eglGetDisplay(None)
assert egl.eglInitialize(display, None, None) and egl.eglBindAPI(0x30A0)
config, found = P(), ctypes.c_int32()
assert egl.eglChooseConfig(display, ints(0x3040, 0x40, 0x3033, 0, 0x3038), ctypes.byref(config), 1, ctypes.byref(found)) and found.value
context()
renderer = gl.glGetString(0x1F01).decode()
assert renderer.startswith('virgl'), renderer
queries = (U * 64)()
gl.glGenQueries(64, queries)                                                                    # names only: a query gets its buffer when it begins
for query in queries:
    stream(0.1)
    stream(0.2)
    gl.glBeginQuery(0x8C2F, query)                                                              # GL_ANY_SAMPLES_PASSED
    gl.glClear(0x4000)
    gl.glEndQuery(0x8C2F)
    stream(0.3)
gl.glFinish()                                                                                   # every stream has run: the results are there or never come
end, lost, result = time.monotonic() + 10, list(queries), U()
while lost and time.monotonic() < end:
    time.sleep(0.05)
    waiting, lost = lost, []
    for query in waiting:
        gl.glGetQueryObjectuiv(query, 0x8867, ctypes.byref(result))                             # GL_QUERY_RESULT_AVAILABLE
        if not result.value:
            lost.append(query)
print('lost', len(lost))
