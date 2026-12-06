/*
$info$
tags: thunklibs|GL
desc: Uses glXGetProcAddress instead of dlsym
$end_info$
*/

#include <cstdio>
#include <cstdlib>
#include <string_view>

#define GL_GLEXT_PROTOTYPES 1
#define GLX_GLXEXT_PROTOTYPES 1

#include "glcorearb.h"

#include <GL/glx.h>
#include <GL/glxext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <xcb/xcb.h>

#define FEX_THUNK_NO_AUTO_VOID_PTR_TRANSLATE
#include "common/Host.h"

template<> inline constexpr bool fex_is_opaque_handle_ptr<_XDisplay> = true;
template<> inline constexpr bool fex_is_opaque_handle_ptr<xcb_connection_t> = true;
template<> inline constexpr bool fex_is_opaque_handle_ptr<__GLXcontextRec> = true;
template<> inline constexpr bool fex_is_opaque_handle_ptr<__GLXFBConfigRec> = true;
#include "common/X11Manager.h"

template<>
struct host_layout<_XDisplay*> {
  _XDisplay* data;
  _XDisplay* guest_display;

  host_layout(guest_layout<_XDisplay*>&);

  ~host_layout();
};

static X11Manager x11_manager;

static void* (*GuestMalloc)(guest_size_t) = nullptr;

host_layout<_XDisplay*>::host_layout(guest_layout<_XDisplay*>& guest)
  : guest_display(guest.force_get_host_pointer()) {
  data = x11_manager.GuestToHostDisplay(guest_display);
}

host_layout<_XDisplay*>::~host_layout() {
  // Flush host-side event queue to make effects of the guest-side connection visible
  x11_manager.HostXFlush(data);
}

// Functions returning _XDisplay* should be handled explicitly via ptr_passthrough
guest_layout<_XDisplay*> to_guest(host_layout<_XDisplay*>) = delete;

static void fexfn_impl_libGL_GL_SetGuestMalloc(uintptr_t GuestTarget, uintptr_t GuestUnpacker) {
  MakeHostTrampolineForGuestFunctionAt(GuestTarget, GuestUnpacker, &GuestMalloc);
}

static void fexfn_impl_libGL_GL_SetGuestXGetVisualInfo(uintptr_t GuestTarget, uintptr_t GuestUnpacker) {
  MakeHostTrampolineForGuestFunctionAt(GuestTarget, GuestUnpacker, &x11_manager.GuestXGetVisualInfo);
}

static void fexfn_impl_libGL_GL_SetGuestXSync(uintptr_t GuestTarget, uintptr_t GuestUnpacker) {
  MakeHostTrampolineForGuestFunctionAt(GuestTarget, GuestUnpacker, &x11_manager.GuestXSync);
}

static void fexfn_impl_libGL_GL_SetGuestXDisplayString(uintptr_t GuestTarget, uintptr_t GuestUnpacker) {
  MakeHostTrampolineForGuestFunctionAt(GuestTarget, GuestUnpacker, &x11_manager.GuestXDisplayString);
}

#include "thunkgen_host_libGL.inl"


#ifndef IS_32BIT_THUNK
#include <atomic>

namespace gl_low4g {

static inline const void* buf_ptr(const void* p, GLenum binding_pname) {
  uintptr_t a = reinterpret_cast<uintptr_t>(p);
  if (!fex_is_low_addr(a) || !fex_low_mem_base()) return p;
  GLint bound = 0;
  fexldr_ptr_libGL_glGetIntegerv(binding_pname, &bound);
  return bound ? p : reinterpret_cast<const void*>(a + fex_low_mem_base());
}

static inline void* buf_ptr_mut(void* p, GLenum binding_pname) {
  return const_cast<void*>(buf_ptr(p, binding_pname));
}

#define GL_LOW4G_WRAP(name, ret, params, call_args) \
  static std::atomic<decltype(&name)> s_real_##name {nullptr}; \
  static ret wrap_##name params { \
    return s_real_##name.load(std::memory_order_acquire) call_args; \
  } \
  static void (*reg_##name(void (*real_fn)()))() { \
    s_real_##name.store(reinterpret_cast<decltype(&name)>(real_fn), std::memory_order_release); \
    return reinterpret_cast<void (*)()>(&wrap_##name); \
  }

GL_LOW4G_WRAP(glBufferData, void, (GLenum t, GLsizeiptr s, const void* d, GLenum u), (t, s, fex_low_to_host_ptr(d), u))
GL_LOW4G_WRAP(glBufferSubData, void, (GLenum t, GLintptr o, GLsizeiptr s, const void* d), (t, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glGetBufferSubData, void, (GLenum t, GLintptr o, GLsizeiptr s, void* d), (t, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glNamedBufferData, void, (GLuint b, GLsizeiptr s, const void* d, GLenum u), (b, s, fex_low_to_host_ptr(d), u))
GL_LOW4G_WRAP(glNamedBufferSubData, void, (GLuint b, GLintptr o, GLsizeiptr s, const void* d), (b, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glGetNamedBufferSubData, void, (GLuint b, GLintptr o, GLsizeiptr s, void* d), (b, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glBufferStorage, void, (GLenum t, GLsizeiptr s, const void* d, GLbitfield f), (t, s, fex_low_to_host_ptr(d), f))
GL_LOW4G_WRAP(glNamedBufferStorage, void, (GLuint b, GLsizeiptr s, const void* d, GLbitfield f), (b, s, fex_low_to_host_ptr(d), f))
GL_LOW4G_WRAP(glClearBufferData, void, (GLenum t, GLenum i, GLenum f, GLenum ty, const void* d), (t, i, f, ty, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glClearBufferSubData, void, (GLenum t, GLenum i, GLintptr o, GLsizeiptr s, GLenum f, GLenum ty, const void* d), (t, i, o, s, f, ty, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glTexImage1D, void, (GLenum t, GLint l, GLint i, GLsizei w, GLint b, GLenum f, GLenum ty, const void* p), (t, l, i, w, b, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexImage2D, void, (GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty, const void* p), (t, l, i, w, h, b, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexImage3D, void, (GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLsizei d, GLint b, GLenum f, GLenum ty, const void* p), (t, l, i, w, h, d, b, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexSubImage1D, void, (GLenum t, GLint l, GLint x, GLsizei w, GLenum f, GLenum ty, const void* p), (t, l, x, w, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexSubImage2D, void, (GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void* p), (t, l, x, y, w, h, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexSubImage3D, void, (GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLenum ty, const void* p), (t, l, x, y, z, w, h, d, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexImage2D, void, (GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLint b, GLsizei s, const void* p), (t, l, i, w, h, b, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexImage3D, void, (GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLsizei d, GLint b, GLsizei s, const void* p), (t, l, i, w, h, d, b, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexSubImage2D, void, (GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLsizei s, const void* p), (t, l, x, y, w, h, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexSubImage3D, void, (GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLsizei s, const void* p), (t, l, x, y, z, w, h, d, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glReadPixels, void, (GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, void* p), (x, y, w, h, f, ty, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetTexImage, void, (GLenum t, GLint l, GLenum f, GLenum ty, void* p), (t, l, f, ty, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glVertexAttribPointer, void, (GLuint i, GLint s, GLenum ty, GLboolean n, GLsizei st, const void* p), (i, s, ty, n, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glVertexAttribIPointer, void, (GLuint i, GLint s, GLenum ty, GLsizei st, const void* p), (i, s, ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glVertexAttribLPointer, void, (GLuint i, GLint s, GLenum ty, GLsizei st, const void* p), (i, s, ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glDrawElements, void, (GLenum m, GLsizei c, GLenum ty, const void* p), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glDrawElementsInstanced, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLsizei ic), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), ic))
GL_LOW4G_WRAP(glDrawElementsBaseVertex, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLint bv), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), bv))
GL_LOW4G_WRAP(glDrawElementsInstancedBaseVertex, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLsizei ic, GLint bv), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), ic, bv))
GL_LOW4G_WRAP(glDrawElementsInstancedBaseInstance, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLsizei ic, GLuint bi), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), ic, bi))
GL_LOW4G_WRAP(glDrawElementsInstancedBaseVertexBaseInstance, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLsizei ic, GLint bv, GLuint bi), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), ic, bv, bi))
GL_LOW4G_WRAP(glDrawRangeElements, void, (GLenum m, GLuint s, GLuint e, GLsizei c, GLenum ty, const void* p), (m, s, e, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glDrawRangeElementsBaseVertex, void, (GLenum m, GLuint s, GLuint e, GLsizei c, GLenum ty, const void* p, GLint bv), (m, s, e, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), bv))

static void (*wrap_proc_addr(std::string_view name, void (*real_fn)()))() {
  if (!real_fn) return nullptr;
#define TRY_WRAP(fn) if (name == #fn) return reg_##fn(real_fn);
  TRY_WRAP(glBufferData)
  TRY_WRAP(glBufferSubData)
  TRY_WRAP(glGetBufferSubData)
  TRY_WRAP(glNamedBufferData)
  TRY_WRAP(glNamedBufferSubData)
  TRY_WRAP(glGetNamedBufferSubData)
  TRY_WRAP(glBufferStorage)
  TRY_WRAP(glNamedBufferStorage)
  TRY_WRAP(glClearBufferData)
  TRY_WRAP(glClearBufferSubData)
  TRY_WRAP(glTexImage1D)
  TRY_WRAP(glTexImage2D)
  TRY_WRAP(glTexImage3D)
  TRY_WRAP(glTexSubImage1D)
  TRY_WRAP(glTexSubImage2D)
  TRY_WRAP(glTexSubImage3D)
  TRY_WRAP(glCompressedTexImage2D)
  TRY_WRAP(glCompressedTexImage3D)
  TRY_WRAP(glCompressedTexSubImage2D)
  TRY_WRAP(glCompressedTexSubImage3D)
  TRY_WRAP(glReadPixels)
  TRY_WRAP(glGetTexImage)
  TRY_WRAP(glVertexAttribPointer)
  TRY_WRAP(glVertexAttribIPointer)
  TRY_WRAP(glVertexAttribLPointer)
  TRY_WRAP(glDrawElements)
  TRY_WRAP(glDrawElementsInstanced)
  TRY_WRAP(glDrawElementsBaseVertex)
  TRY_WRAP(glDrawElementsInstancedBaseVertex)
  TRY_WRAP(glDrawElementsInstancedBaseInstance)
  TRY_WRAP(glDrawElementsInstancedBaseVertexBaseInstance)
  TRY_WRAP(glDrawRangeElements)
  TRY_WRAP(glDrawRangeElementsBaseVertex)
#undef TRY_WRAP
  return real_fn;
}

static void wrap_static_loaders() {
#define WRAP_LDR(fn) if (fexldr_ptr_libGL_##fn) fexldr_ptr_libGL_##fn = reinterpret_cast<decltype(fexldr_ptr_libGL_##fn)>(reg_##fn(reinterpret_cast<void (*)()>(fexldr_ptr_libGL_##fn)));
  WRAP_LDR(glBufferData)
  WRAP_LDR(glBufferSubData)
  WRAP_LDR(glGetBufferSubData)
  WRAP_LDR(glNamedBufferData)
  WRAP_LDR(glNamedBufferSubData)
  WRAP_LDR(glGetNamedBufferSubData)
  WRAP_LDR(glBufferStorage)
  WRAP_LDR(glNamedBufferStorage)
  WRAP_LDR(glClearBufferData)
  WRAP_LDR(glClearBufferSubData)
  WRAP_LDR(glTexImage1D)
  WRAP_LDR(glTexImage2D)
  WRAP_LDR(glTexImage3D)
  WRAP_LDR(glTexSubImage1D)
  WRAP_LDR(glTexSubImage2D)
  WRAP_LDR(glTexSubImage3D)
  WRAP_LDR(glCompressedTexImage2D)
  WRAP_LDR(glCompressedTexImage3D)
  WRAP_LDR(glCompressedTexSubImage2D)
  WRAP_LDR(glCompressedTexSubImage3D)
  WRAP_LDR(glReadPixels)
  WRAP_LDR(glGetTexImage)
  WRAP_LDR(glVertexAttribPointer)
  WRAP_LDR(glVertexAttribIPointer)
  WRAP_LDR(glVertexAttribLPointer)
  WRAP_LDR(glDrawElements)
  WRAP_LDR(glDrawElementsInstanced)
  WRAP_LDR(glDrawElementsBaseVertex)
  WRAP_LDR(glDrawElementsInstancedBaseVertex)
  WRAP_LDR(glDrawElementsInstancedBaseInstance)
  WRAP_LDR(glDrawElementsInstancedBaseVertexBaseInstance)
  WRAP_LDR(glDrawRangeElements)
  WRAP_LDR(glDrawRangeElementsBaseVertex)
#undef WRAP_LDR
}

} // namespace gl_low4g
#endif // !IS_32BIT_THUNK

auto fexfn_impl_libGL_glXGetProcAddress(const GLubyte* name) -> void (*)() {
  using VoidFn = void (*)();
  std::string_view name_sv {reinterpret_cast<const char*>(name)};
  if (name_sv == "glCompileShaderIncludeARB") {
    return (VoidFn)fexfn_impl_libGL_glCompileShaderIncludeARB;
  } else if (name_sv == "glCreateShaderProgramv") {
    return (VoidFn)fexfn_impl_libGL_glCreateShaderProgramv;
  } else if (name_sv == "glGetBufferPointerv") {
    return (VoidFn)fexfn_impl_libGL_glGetBufferPointerv;
  } else if (name_sv == "glGetBufferPointervARB") {
    return (VoidFn)fexfn_impl_libGL_glGetBufferPointervARB;
  } else if (name_sv == "glGetNamedBufferPointerv") {
    return (VoidFn)fexfn_impl_libGL_glGetNamedBufferPointerv;
  } else if (name_sv == "glGetNamedBufferPointervEXT") {
    return (VoidFn)fexfn_impl_libGL_glGetNamedBufferPointervEXT;
  } else if (name_sv == "glGetPointerv") {
    return (VoidFn)fexfn_impl_libGL_glGetPointerv;
  } else if (name_sv == "glGetPointervEXT") {
    return (VoidFn)fexfn_impl_libGL_glGetPointervEXT;
  } else if (name_sv == "glGetPointeri_vEXT") {
    return (VoidFn)fexfn_impl_libGL_glGetPointeri_vEXT;
  } else if (name_sv == "glGetPointerIndexedvEXT") {
    return (VoidFn)fexfn_impl_libGL_glGetPointerIndexedvEXT;
  } else if (name_sv == "glGetVariantPointervEXT") {
    return (VoidFn)fexfn_impl_libGL_glGetVariantPointervEXT;
  } else if (name_sv == "glGetVertexAttribPointervARB") {
    return (VoidFn)fexfn_impl_libGL_glGetVertexAttribPointervARB;
  } else if (name_sv == "glGetVertexAttribPointerv") {
    return (VoidFn)fexfn_impl_libGL_glGetVertexAttribPointerv;
  } else if (name_sv == "glGetVertexAttribPointervNV") {
    return (VoidFn)fexfn_impl_libGL_glGetVertexAttribPointervNV;
  } else if (name_sv == "glGetVertexArrayPointeri_vEXT") {
    return (VoidFn)fexfn_impl_libGL_glGetVertexArrayPointeri_vEXT;
  } else if (name_sv == "glGetVertexArrayPointervEXT") {
    return (VoidFn)fexfn_impl_libGL_glGetVertexArrayPointervEXT;
  } else if (name_sv == "glShaderSource") {
    return (VoidFn)fexfn_impl_libGL_glShaderSource;
  } else if (name_sv == "glShaderSourceARB") {
    return (VoidFn)fexfn_impl_libGL_glShaderSourceARB;
#ifdef IS_32BIT_THUNK
  } else if (name_sv == "glBindBuffersRange") {
    return (VoidFn)fexfn_impl_libGL_glBindBuffersRange;
  } else if (name_sv == "glBindVertexBuffers") {
    return (VoidFn)fexfn_impl_libGL_glBindVertexBuffers;
  } else if (name_sv == "glGetUniformIndices") {
    return (VoidFn)fexfn_impl_libGL_glGetUniformIndices;
  } else if (name_sv == "glVertexArrayVertexBuffers") {
    return (VoidFn)fexfn_impl_libGL_glVertexArrayVertexBuffers;
#endif
  } else if (name_sv == "glXChooseFBConfig") {
    return (VoidFn)fexfn_impl_libGL_glXChooseFBConfig;
  } else if (name_sv == "glXChooseFBConfigSGIX") {
    return (VoidFn)fexfn_impl_libGL_glXChooseFBConfigSGIX;
  } else if (name_sv == "glXGetCurrentDisplay") {
    return (VoidFn)fexfn_impl_libGL_glXGetCurrentDisplay;
  } else if (name_sv == "glXGetCurrentDisplayEXT") {
    return (VoidFn)fexfn_impl_libGL_glXGetCurrentDisplayEXT;
  } else if (name_sv == "glXGetFBConfigs") {
    return (VoidFn)fexfn_impl_libGL_glXGetFBConfigs;
  } else if (name_sv == "glXGetFBConfigFromVisualSGIX") {
    return (VoidFn)fexfn_impl_libGL_glXGetFBConfigFromVisualSGIX;
  } else if (name_sv == "glXGetVisualFromFBConfigSGIX") {
    return (VoidFn)fexfn_impl_libGL_glXGetVisualFromFBConfigSGIX;
  } else if (name_sv == "glXChooseVisual") {
    return (VoidFn)fexfn_impl_libGL_glXChooseVisual;
  } else if (name_sv == "glXCreateContext") {
    return (VoidFn)fexfn_impl_libGL_glXCreateContext;
  } else if (name_sv == "glXCreateGLXPixmap") {
    return (VoidFn)fexfn_impl_libGL_glXCreateGLXPixmap;
  } else if (name_sv == "glXCreateGLXPixmapMESA") {
    return (VoidFn)fexfn_impl_libGL_glXCreateGLXPixmapMESA;
  } else if (name_sv == "glXGetConfig") {
    return (VoidFn)fexfn_impl_libGL_glXGetConfig;
  } else if (name_sv == "glXGetVisualFromFBConfig") {
    return (VoidFn)fexfn_impl_libGL_glXGetVisualFromFBConfig;
#ifdef IS_32BIT_THUNK
  } else if (name_sv == "glXGetSelectedEvent") {
    return (VoidFn)fexfn_impl_libGL_glXGetSelectedEvent;
  } else if (name_sv == "glXGetSelectedEventSGIX") {
    return (VoidFn)fexfn_impl_libGL_glXGetSelectedEventSGIX;
#endif
  }
  VoidFn real = (VoidFn)glXGetProcAddress((const GLubyte*)name);
#ifndef IS_32BIT_THUNK
  return gl_low4g::wrap_proc_addr(name_sv, real);
#else
  return real;
#endif
}

// TODO: unsigned int *glXEnumerateVideoDevicesNV (Display *dpy, int screen, int *nelements);


void fexfn_impl_libGL_glCompileShaderIncludeARB(GLuint a_0, GLsizei Count, guest_layout<const GLchar* const*> a_2, const GLint* a_3) {
#ifndef IS_32BIT_THUNK
  const char* const* sources = a_2.force_get_host_pointer();
  if (fex_low_mem_base() && sources && Count > 0) {
    auto repacked = (const char**)alloca(Count * sizeof(const char*));
    for (GLsizei i = 0; i < Count; ++i) {
      repacked[i] = fex_low_to_host_ptr(sources[i]);
    }
    sources = repacked;
  }
#else
  auto sources = (const char**)alloca(Count * sizeof(const char*));
  for (GLsizei i = 0; i < Count; ++i) {
    sources[i] = host_layout<const char* const> {a_2.get_pointer()[i]}.data;
  }
#endif
  return fexldr_ptr_libGL_glCompileShaderIncludeARB(a_0, Count, sources, a_3);
}

GLuint fexfn_impl_libGL_glCreateShaderProgramv(GLuint a_0, GLsizei count, guest_layout<const GLchar* const*> a_2) {
#ifndef IS_32BIT_THUNK
  const char* const* sources = a_2.force_get_host_pointer();
  if (fex_low_mem_base() && sources && count > 0) {
    auto repacked = (const char**)alloca(count * sizeof(const char*));
    for (GLsizei i = 0; i < count; ++i) {
      repacked[i] = fex_low_to_host_ptr(sources[i]);
    }
    sources = repacked;
  }
#else
  auto sources = (const char**)alloca(count * sizeof(const char*));
  for (GLsizei i = 0; i < count; ++i) {
    sources[i] = host_layout<const char* const> {a_2.get_pointer()[i]}.data;
  }
#endif
  return fexldr_ptr_libGL_glCreateShaderProgramv(a_0, count, sources);
}

void fexfn_impl_libGL_glGetBufferPointerv(GLenum a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetBufferPointerv(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetBufferPointervARB(GLenum a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetBufferPointervARB(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetNamedBufferPointerv(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetNamedBufferPointerv(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetNamedBufferPointervEXT(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetNamedBufferPointervEXT(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetPointerv(GLenum a_0, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetPointerv(a_0, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetPointervEXT(GLenum a_0, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetPointervEXT(a_0, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetPointeri_vEXT(GLenum a_0, GLuint a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetPointeri_vEXT(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetPointerIndexedvEXT(GLenum a_0, GLuint a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetPointerIndexedvEXT(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVariantPointervEXT(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVariantPointervEXT(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVertexAttribPointervARB(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVertexAttribPointervARB(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVertexAttribPointerv(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVertexAttribPointerv(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVertexAttribPointervNV(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVertexAttribPointervNV(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVertexArrayPointeri_vEXT(GLuint a_0, GLuint a_1, GLenum a_2, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVertexArrayPointeri_vEXT(a_0, a_1, a_2, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVertexArrayPointervEXT(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVertexArrayPointervEXT(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glShaderSource(GLuint a_0, GLsizei count, guest_layout<const GLchar* const*> a_2, const GLint* a_3) {
#ifndef IS_32BIT_THUNK
  const char* const* sources = a_2.force_get_host_pointer();
  if (fex_low_mem_base() && sources && count > 0) {
    auto repacked = (const char**)alloca(count * sizeof(const char*));
    for (GLsizei i = 0; i < count; ++i) {
      repacked[i] = fex_low_to_host_ptr(sources[i]);
    }
    sources = repacked;
  }
#else
  auto sources = (const char**)alloca(count * sizeof(const char*));
  for (GLsizei i = 0; i < count; ++i) {
    sources[i] = host_layout<const char* const> {a_2.get_pointer()[i]}.data;
  }
#endif
  return fexldr_ptr_libGL_glShaderSource(a_0, count, sources, a_3);
}

void fexfn_impl_libGL_glShaderSourceARB(GLuint a_0, GLsizei count, guest_layout<const GLcharARB**> a_2, const GLint* a_3) {
#ifndef IS_32BIT_THUNK
  const char** sources = a_2.force_get_host_pointer();
  if (fex_low_mem_base() && sources && count > 0) {
    auto repacked = (const char**)alloca(count * sizeof(const char*));
    for (GLsizei i = 0; i < count; ++i) {
      repacked[i] = fex_low_to_host_ptr(sources[i]);
    }
    sources = repacked;
  }
#else
  auto sources = (const char**)alloca(count * sizeof(const char*));
  for (GLsizei i = 0; i < count; ++i) {
    sources[i] = a_2.get_pointer()[i].force_get_host_pointer();
  }
#endif
  return fexldr_ptr_libGL_glShaderSourceARB(a_0, count, sources, a_3);
}

// Relocate data to guest heap so it can be called with XFree.
// The memory at the given host location will be de-allocated.
template<typename T>
guest_layout<T*> RelocateArrayToGuestHeap(T* Data, int NumItems) {
  if (!Data) {
    return guest_layout<T*> {.data = 0};
  }

  guest_layout<T*> GuestData;
  GuestData.data = reinterpret_cast<uintptr_t>(GuestMalloc(sizeof(guest_layout<T>) * NumItems));
  for (int Index = 0; Index < NumItems; ++Index) {
    GuestData.get_pointer()[Index] = to_guest(to_host_layout(Data[Index]));
  }
  x11_manager.HostXFree(Data);
  return GuestData;
}

// Maps to a host-side XVisualInfo, which must be XFree'ed by the caller.
static XVisualInfo* LookupHostVisualInfo(Display* HostDisplay, guest_layout<XVisualInfo*> GuestInfo) {
  if (!GuestInfo.data) {
    return nullptr;
  }

  int num_matches;
  auto HostInfo = host_layout<XVisualInfo> {*GuestInfo.get_pointer()}.data;
  auto ret = x11_manager.HostXGetVisualInfo(HostDisplay, uint64_t {VisualScreenMask | VisualIDMask}, &HostInfo, &num_matches);
  if (num_matches != 1) {
    fprintf(stderr, "ERROR: Did not find unique host XVisualInfo\n");
    std::abort();
  }
  return ret;
}

// Maps to a guest-side XVisualInfo and destroys the host argument.
static guest_layout<XVisualInfo*> MapToGuestVisualInfo(Display* HostDisplay, XVisualInfo* HostInfo) {
  if (!HostInfo) {
    return guest_layout<XVisualInfo*> {.data = 0};
  }

  auto guest_display = x11_manager.HostToGuestDisplay(HostDisplay);
#ifndef IS_32BIT_THUNK
  int num_matches;
  auto GuestInfo = to_guest(to_host_layout(*HostInfo));
#else
  GuestStackBumpAllocator GuestStack;
  auto& num_matches = *GuestStack.New<int>();
  auto& GuestInfo = *GuestStack.New<guest_layout<XVisualInfo>>(to_guest(to_host_layout(*HostInfo)));
#endif
  auto ret = x11_manager.GuestXGetVisualInfo(guest_display.get_pointer(), VisualScreenMask | VisualIDMask, &GuestInfo, &num_matches);

  if (num_matches != 1) {
    fprintf(stderr, "ERROR: Did not find unique guest XVisualInfo\n");
    std::abort();
  }

  // We effectively relocated the VisualInfo, so free the original one now
  x11_manager.HostXFree(HostInfo);
  guest_layout<XVisualInfo*> GuestRet;
  GuestRet.data = reinterpret_cast<uintptr_t>(ret);
  return GuestRet;
}

guest_layout<GLXFBConfig*> fexfn_impl_libGL_glXChooseFBConfig(Display* Display, int Screen, const int* Attributes, int* NumItems) {
  auto ret = fexldr_ptr_libGL_glXChooseFBConfig(Display, Screen, Attributes, NumItems);
  return RelocateArrayToGuestHeap(ret, *NumItems);
}

guest_layout<GLXFBConfigSGIX*> fexfn_impl_libGL_glXChooseFBConfigSGIX(Display* Display, int Screen, int* Attributes, int* NumItems) {
  auto ret = fexldr_ptr_libGL_glXChooseFBConfigSGIX(Display, Screen, Attributes, NumItems);
  return RelocateArrayToGuestHeap(ret, *NumItems);
}

guest_layout<_XDisplay*> fexfn_impl_libGL_glXGetCurrentDisplay() {
  auto ret = fexldr_ptr_libGL_glXGetCurrentDisplay();
  return x11_manager.HostToGuestDisplay(ret);
}

guest_layout<_XDisplay*> fexfn_impl_libGL_glXGetCurrentDisplayEXT() {
  auto ret = fexldr_ptr_libGL_glXGetCurrentDisplayEXT();
  return x11_manager.HostToGuestDisplay(ret);
}

guest_layout<GLXFBConfig*> fexfn_impl_libGL_glXGetFBConfigs(Display* Display, int Screen, int* NumItems) {
  auto ret = fexldr_ptr_libGL_glXGetFBConfigs(Display, Screen, NumItems);
  return RelocateArrayToGuestHeap(ret, *NumItems);
}

GLXFBConfigSGIX fexfn_impl_libGL_glXGetFBConfigFromVisualSGIX(Display* Display, guest_layout<XVisualInfo*> Info) {
  auto HostInfo = LookupHostVisualInfo(Display, Info);
  auto ret = fexldr_ptr_libGL_glXGetFBConfigFromVisualSGIX(Display, HostInfo);
  x11_manager.HostXFree(HostInfo);
  return ret;
}

guest_layout<XVisualInfo*> fexfn_impl_libGL_glXGetVisualFromFBConfigSGIX(Display* Display, GLXFBConfigSGIX Config) {
  return MapToGuestVisualInfo(Display, fexldr_ptr_libGL_glXGetVisualFromFBConfigSGIX(Display, Config));
}

guest_layout<XVisualInfo*> fexfn_impl_libGL_glXChooseVisual(Display* Display, int Screen, int* Attributes) {
  return MapToGuestVisualInfo(Display, fexldr_ptr_libGL_glXChooseVisual(Display, Screen, Attributes));
}

GLXContext fexfn_impl_libGL_glXCreateContext(Display* Display, guest_layout<XVisualInfo*> Info, GLXContext ShareList, Bool Direct) {
  auto HostInfo = LookupHostVisualInfo(Display, Info);
  auto ret = fexldr_ptr_libGL_glXCreateContext(Display, HostInfo, ShareList, Direct);
  x11_manager.HostXFree(HostInfo);
  return ret;
}

GLXPixmap fexfn_impl_libGL_glXCreateGLXPixmap(Display* Display, guest_layout<XVisualInfo*> Info, Pixmap Pixmap) {
  auto HostInfo = LookupHostVisualInfo(Display, Info);
  auto ret = fexldr_ptr_libGL_glXCreateGLXPixmap(Display, HostInfo, Pixmap);
  x11_manager.HostXFree(HostInfo);
  return ret;
}

GLXPixmap fexfn_impl_libGL_glXCreateGLXPixmapMESA(Display* Display, guest_layout<XVisualInfo*> Info, Pixmap Pixmap, Colormap Colormap) {
  auto HostInfo = LookupHostVisualInfo(Display, Info);
  auto ret = fexldr_ptr_libGL_glXCreateGLXPixmapMESA(Display, HostInfo, Pixmap, Colormap);
  x11_manager.HostXFree(HostInfo);
  return ret;
}

int fexfn_impl_libGL_glXGetConfig(Display* Display, guest_layout<XVisualInfo*> Info, int Attribute, int* Value) {
  auto HostInfo = LookupHostVisualInfo(Display, Info);
  auto ret = fexldr_ptr_libGL_glXGetConfig(Display, HostInfo, Attribute, Value);
  x11_manager.HostXFree(HostInfo);
  return ret;
}

guest_layout<XVisualInfo*> fexfn_impl_libGL_glXGetVisualFromFBConfig(Display* Display, GLXFBConfig Config) {
  return MapToGuestVisualInfo(Display, fexldr_ptr_libGL_glXGetVisualFromFBConfig(Display, Config));
}

#ifdef IS_32BIT_THUNK
void fexfn_impl_libGL_glBindBuffersRange(GLenum a_0, GLuint a_1, GLsizei Count, const GLuint* a_3, guest_layout<const int*> Offsets,
                                         guest_layout<const int*> Sizes) {
  auto HostOffsets = (GLintptr*)alloca(Count * sizeof(GLintptr));
  auto HostSizes = (GLsizeiptr*)alloca(Count * sizeof(GLsizeiptr));
  for (int i = 0; i < Count; ++i) {
    HostOffsets[i] = Offsets.get_pointer()[i].data;
    HostSizes[i] = Sizes.get_pointer()[i].data;
  }
  return fexldr_ptr_libGL_glBindBuffersRange(a_0, a_1, Count, a_3, HostOffsets, HostSizes);
}

void fexfn_impl_libGL_glBindVertexBuffers(GLuint a_0, GLsizei count, const GLuint* a_2, guest_layout<const int*> Offsets, const GLsizei* a_4) {
  auto HostOffsets = (GLintptr*)alloca(count * sizeof(GLintptr));
  for (int i = 0; i < count; ++i) {
    HostOffsets[i] = Offsets.get_pointer()[i].data;
  }
  fexldr_ptr_libGL_glBindVertexBuffers(a_0, count, a_2, HostOffsets, a_4);
}

void fexfn_impl_libGL_glGetUniformIndices(GLuint a_0, GLsizei Count, guest_layout<const GLchar* const*> Names, GLuint* a_3) {
  auto HostNames = (const GLchar**)alloca(Count * sizeof(GLintptr));
  for (int i = 0; i < Count; ++i) {
    HostNames[i] = host_layout<const char* const> {Names.get_pointer()[i]}.data;
  }
  fexldr_ptr_libGL_glGetUniformIndices(a_0, Count, HostNames, a_3);
}

void fexfn_impl_libGL_glVertexArrayVertexBuffers(GLuint a_0, GLuint a_1, GLsizei count, const GLuint* a_3, guest_layout<const int*> Offsets,
                                                 const GLsizei* a_5) {
  auto HostOffsets = (GLintptr*)alloca(count * sizeof(GLintptr));
  for (int i = 0; i < count; ++i) {
    HostOffsets[i] = Offsets.get_pointer()[i].data;
  }
  fexldr_ptr_libGL_glVertexArrayVertexBuffers(a_0, a_1, count, a_3, HostOffsets, a_5);
}

void fexfn_impl_libGL_glXGetSelectedEvent(Display* Display, GLXDrawable Drawable, guest_layout<uint32_t*> Mask) {
  unsigned long HostMask;
  fexldr_ptr_libGL_glXGetSelectedEvent(Display, Drawable, &HostMask);
  *Mask.get_pointer() = HostMask;
}
void fexfn_impl_libGL_glXGetSelectedEventSGIX(Display* Display, GLXDrawable Drawable, guest_layout<uint32_t*> Mask) {
  unsigned long HostMask;
  fexldr_ptr_libGL_glXGetSelectedEventSGIX(Display, Drawable, &HostMask);
  *Mask.get_pointer() = HostMask;
}
#endif

extern "C" {
ExportEntry* fexthunks_exports_libGL() {
  if (!fexldr_init_libGL()) {
    return nullptr;
  }
#ifndef IS_32BIT_THUNK
  gl_low4g::wrap_static_loaders();
#endif
  return exports;
}
}
