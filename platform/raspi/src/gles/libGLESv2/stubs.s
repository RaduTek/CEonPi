;
; stubs.s - the OpenGL ES 2.0 functions of libGLESv2.dll, CEonPi: each one
; jumps to its namesake in libEGL.dll (exported there as khrn_gl*). Arguments,
; on the stack too, and results stay untouched.
;
    INCLUDE kxarm.h

    TEXTAREA

    MACRO
    GLSTUB $name
    IMPORT __imp_khrn_$name
    LEAF_ENTRY $name
    ldr     r12, =__imp_khrn_$name
    ldr     pc, [r12]
    ENTRY_END $name
    LTORG
    MEND

    GLSTUB glActiveTexture
    GLSTUB glAttachShader
    GLSTUB glBindAttribLocation
    GLSTUB glBindBuffer
    GLSTUB glBindFramebuffer
    GLSTUB glBindRenderbuffer
    GLSTUB glBindTexture
    GLSTUB glBlendColor
    GLSTUB glBlendEquation
    GLSTUB glBlendEquationSeparate
    GLSTUB glBlendFunc
    GLSTUB glBlendFuncSeparate
    GLSTUB glBufferData
    GLSTUB glBufferSubData
    GLSTUB glCheckFramebufferStatus
    GLSTUB glClear
    GLSTUB glClearColor
    GLSTUB glClearDepthf
    GLSTUB glClearStencil
    GLSTUB glColorMask
    GLSTUB glCompileShader
    GLSTUB glCompressedTexImage2D
    GLSTUB glCompressedTexSubImage2D
    GLSTUB glCopyTexImage2D
    GLSTUB glCopyTexSubImage2D
    GLSTUB glCreateProgram
    GLSTUB glCreateShader
    GLSTUB glCullFace
    GLSTUB glDeleteBuffers
    GLSTUB glDeleteFramebuffers
    GLSTUB glDeleteTextures
    GLSTUB glDeleteProgram
    GLSTUB glDeleteRenderbuffers
    GLSTUB glDeleteShader
    GLSTUB glDetachShader
    GLSTUB glDepthFunc
    GLSTUB glDepthMask
    GLSTUB glDepthRangef
    GLSTUB glDisable
    GLSTUB glDisableVertexAttribArray
    GLSTUB glDrawArrays
    GLSTUB glDrawElements
    GLSTUB glEnable
    GLSTUB glEnableVertexAttribArray
    GLSTUB glFinish
    GLSTUB glFlush
    GLSTUB glFramebufferRenderbuffer
    GLSTUB glFramebufferTexture2D
    GLSTUB glFrontFace
    GLSTUB glGenBuffers
    GLSTUB glGenerateMipmap
    GLSTUB glGenFramebuffers
    GLSTUB glGenRenderbuffers
    GLSTUB glGenTextures
    GLSTUB glGetActiveAttrib
    GLSTUB glGetActiveUniform
    GLSTUB glGetAttachedShaders
    GLSTUB glGetAttribLocation
    GLSTUB glGetBooleanv
    GLSTUB glGetBufferParameteriv
    GLSTUB glGetError
    GLSTUB glGetFloatv
    GLSTUB glGetFramebufferAttachmentParameteriv
    GLSTUB glGetIntegerv
    GLSTUB glGetProgramiv
    GLSTUB glGetProgramInfoLog
    GLSTUB glGetRenderbufferParameteriv
    GLSTUB glGetShaderiv
    GLSTUB glGetShaderInfoLog
    GLSTUB glGetShaderPrecisionFormat
    GLSTUB glGetShaderSource
    GLSTUB glGetString
    GLSTUB glGetTexParameterfv
    GLSTUB glGetTexParameteriv
    GLSTUB glGetUniformfv
    GLSTUB glGetUniformiv
    GLSTUB glGetUniformLocation
    GLSTUB glGetVertexAttribfv
    GLSTUB glGetVertexAttribiv
    GLSTUB glGetVertexAttribPointerv
    GLSTUB glHint
    GLSTUB glIsBuffer
    GLSTUB glIsEnabled
    GLSTUB glIsFramebuffer
    GLSTUB glIsProgram
    GLSTUB glIsRenderbuffer
    GLSTUB glIsShader
    GLSTUB glIsTexture
    GLSTUB glLineWidth
    GLSTUB glLinkProgram
    GLSTUB glPixelStorei
    GLSTUB glPolygonOffset
    GLSTUB glReadPixels
    GLSTUB glReleaseShaderCompiler
    GLSTUB glRenderbufferStorage
    GLSTUB glSampleCoverage
    GLSTUB glScissor
    GLSTUB glShaderBinary
    GLSTUB glShaderSource
    GLSTUB glStencilFunc
    GLSTUB glStencilFuncSeparate
    GLSTUB glStencilMask
    GLSTUB glStencilMaskSeparate
    GLSTUB glStencilOp
    GLSTUB glStencilOpSeparate
    GLSTUB glTexImage2D
    GLSTUB glTexParameterf
    GLSTUB glTexParameterfv
    GLSTUB glTexParameteri
    GLSTUB glTexParameteriv
    GLSTUB glTexSubImage2D
    GLSTUB glUniform1f
    GLSTUB glUniform1fv
    GLSTUB glUniform1i
    GLSTUB glUniform1iv
    GLSTUB glUniform2f
    GLSTUB glUniform2fv
    GLSTUB glUniform2i
    GLSTUB glUniform2iv
    GLSTUB glUniform3f
    GLSTUB glUniform3fv
    GLSTUB glUniform3i
    GLSTUB glUniform3iv
    GLSTUB glUniform4f
    GLSTUB glUniform4fv
    GLSTUB glUniform4i
    GLSTUB glUniform4iv
    GLSTUB glUniformMatrix2fv
    GLSTUB glUniformMatrix3fv
    GLSTUB glUniformMatrix4fv
    GLSTUB glUseProgram
    GLSTUB glValidateProgram
    GLSTUB glVertexAttrib1f
    GLSTUB glVertexAttrib1fv
    GLSTUB glVertexAttrib2f
    GLSTUB glVertexAttrib2fv
    GLSTUB glVertexAttrib3f
    GLSTUB glVertexAttrib3fv
    GLSTUB glVertexAttrib4f
    GLSTUB glVertexAttrib4fv
    GLSTUB glVertexAttribPointer
    GLSTUB glViewport

    END
