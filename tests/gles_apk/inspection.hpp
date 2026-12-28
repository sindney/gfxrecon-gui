// Opt-in real GLES3 inspection fixture: launch with the normal capture
// command's --args inspection. The default GLES2 fixture remains unchanged.
bool inspection_requested(Fixture* fixture){
    JNIEnv* env=nullptr;bool detach=false;
    if(fixture->app->activity->vm->GetEnv(reinterpret_cast<void**>(&env),JNI_VERSION_1_6)!=JNI_OK){
        if(fixture->app->activity->vm->AttachCurrentThread(&env,nullptr)!=JNI_OK)return false;detach=true;
    }
    bool result=false;const auto activity=fixture->app->activity->clazz;const auto type=env->GetObjectClass(activity);
    const auto getIntent=env->GetMethodID(type,"getIntent","()Landroid/content/Intent;");const auto intent=env->CallObjectMethod(activity,getIntent);
    if(intent){const auto intentType=env->GetObjectClass(intent);const auto getString=env->GetMethodID(intentType,"getStringExtra","(Ljava/lang/String;)Ljava/lang/String;");
        const auto key=env->NewStringUTF("args");const auto text=static_cast<jstring>(env->CallObjectMethod(intent,getString,key));
        if(text){const auto* value=env->GetStringUTFChars(text,nullptr);
            if(value){fixture->density_indexed=std::strcmp(value,"density-indexed")==0;fixture->density=fixture->density_indexed||std::strcmp(value,"density")==0;}
            if(value){fixture->inventory=std::strcmp(value,"inventory")==0;fixture->palette=std::strcmp(value,"palette")==0||fixture->inventory;}
            if(value){
                fixture->draw_fbo_fixture=std::strcmp(value,"draw-fbo")==0;
                fixture->inspection_multidraw=std::strcmp(value,"inspection-multidraw")==0||std::strcmp(value,"inspection-multidraw-direct")==0;
                fixture->inspection_multi_direct=std::strcmp(value,"inspection-multidraw-direct")==0;
                fixture->inspection_pipeline=std::strcmp(value,"inspection-pipeline")==0;
                fixture->inspection_occluded=std::strcmp(value,"inspection-diagnostics")==0;
                fixture->inspection_texture_replace=std::strcmp(value,"inspection-texture-replace")==0;
                fixture->inspection_texture_batch=std::strcmp(value,"texture-batch")==0;
                fixture->inspection_astc=std::strcmp(value,"inspection-astc")==0||fixture->inspection_texture_replace;
                result=std::strcmp(value,"inspection")==0||fixture->inspection_multidraw||fixture->inspection_pipeline||
                       fixture->inspection_occluded||fixture->inspection_astc||fixture->draw_fbo_fixture||fixture->inspection_texture_batch;
            }
            if(value)env->ReleaseStringUTFChars(text,value);env->DeleteLocalRef(text);}
        env->DeleteLocalRef(key);env->DeleteLocalRef(intentType);env->DeleteLocalRef(intent);
    }
    if(env->ExceptionCheck()){env->ExceptionClear();result=false;}env->DeleteLocalRef(type);if(detach)fixture->app->activity->vm->DetachCurrentThread();
    LOGI("Inspection fixture mode: %s",result?"GLES3 indexed/instanced + mip/layer/cube/volume":"default GLES2");return result;
}

void destroy_inspection(Fixture* f){
    if (f->inspection_texture_batch) {
        glDeleteProgram(f->batch_second_program);
        glDeleteTextures(2, f->batch_textures);
        f->batch_second_program = 0;
        return;
    }
    if (f->draw_fbo_fixture) {
        glDeleteFramebuffers(2, f->pass_fbos);
        glDeleteTextures(2, f->pass_textures);
        return;
    }
    glDeleteVertexArrays(1,&f->inspection_vao);glDeleteBuffers(1,&f->inspection_index);glDeleteBuffers(1,&f->inspection_instances);
    glDeleteBuffers(1,&f->inspection_commands);glDeleteProgram(f->inspection_compute);f->inspection_commands=f->inspection_compute=0;
    glDeleteProgramPipelines(1,&f->inspection_program_pipeline);glDeleteProgram(f->inspection_vertex_program);f->inspection_program_pipeline=f->inspection_vertex_program=0;
    glDeleteFramebuffers(1,&f->inspection_fbo);glDeleteTextures(1,&f->inspection_color);glDeleteTextures(1,&f->inspection_depth);glDeleteTextures(4,f->inspection_textures);
    f->inspection_vao=f->inspection_index=f->inspection_instances=f->inspection_fbo=f->inspection_color=f->inspection_depth=0;
    for(auto& texture:f->inspection_textures)texture=0;
}

void upload_inspection_astc(int baseWidth, int baseHeight) {
    // Three constant-color ASTC 4x4 blocks generated with the bundled astcenc.
    constexpr GLenum format = 0x93B0; // GL_COMPRESSED_RGBA_ASTC_4x4_KHR
    constexpr GLubyte prefix[] = {0xfc, 0xfd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    constexpr GLubyte colors[][3] = {{233, 53, 42}, {33, 177, 68}, {46, 84, 201}};
    glTexStorage2D(GL_TEXTURE_2D, 3, format, baseWidth, baseHeight);
    for (int mip = 0; mip < 3; ++mip) {
        const int width = baseWidth >> mip, height = baseHeight >> mip;
        const int columns = width / 4, rows = height / 4;
        std::vector<GLubyte> blocks(size_t(columns) * rows * 16, 255);
        for (int y = 0; y < rows; ++y) {
            for (int x = 0; x < columns; ++x) {
                auto* block = blocks.data() + (y * columns + x) * 16;
                const auto& rgb = colors[(mip + ((x / 8 + y / 8) & 1)) % 3];
                std::copy(std::begin(prefix), std::end(prefix), block);
                for (int channel = 0; channel < 3; ++channel) {
                    block[8 + channel * 2] = rgb[channel];
                    block[9 + channel * 2] = rgb[channel];
                }
            }
        }
        glCompressedTexSubImage2D(GL_TEXTURE_2D, mip, 0, 0, width, height, format, GLsizei(blocks.size()), blocks.data());
    }
}

bool initialize_draw_fbo(Fixture* f) {
    const char* vertex = R"(#version 300 es
out highp vec2 v_uv;
uniform vec4 u_clip[2];
void main() {
    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);
    gl_Position = vec4(p, 0, 1) * u_clip[1] + u_clip[0];
    v_uv = p * 0.5 + 0.5;
}
)";
    const char* fragment = R"(#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D image;
uniform int pass_state[2];
out vec4 color;
void main() {
    int pass_mode = pass_state[0] + pass_state[1];
    if (pass_mode == 0) color = vec4(0.2, 0.4, 0.6, 1.0);
    else if (pass_mode == 1) color = vec4(texture(image, v_uv).rgb * vec3(0.25, 0.5, 0.8) + vec3(0.25, 0.1, 0.0), 1.0);
    else color = texture(image, v_uv);
}
)";
    f->program = link_program(vertex, fragment);
    if (!f->program) return false;
    glUseProgram(f->program);
    const GLfloat clip[] = {0, 0, 0, 0, 1, 1, 1, 1};
    glUniform4fv(glGetUniformLocation(f->program, "u_clip[0]"), 2, clip);
    f->pass_uniform = glGetUniformLocation(f->program, "pass_state[1]");
    glUniform1i(glGetUniformLocation(f->program, "image"), 0);
    glGenTextures(2, f->pass_textures);
    glGenFramebuffers(2, f->pass_fbos);
    for (size_t i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, f->pass_textures[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 128, 64);
        glBindFramebuffer(GL_FRAMEBUFFER, f->pass_fbos[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, f->pass_textures[i], 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return false;
    }
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_DITHER);
    return glGetError() == GL_NO_ERROR;
}

void render_draw_fbo(Fixture* f) {
    // One program bind for three draws. The last two consume the results of the previous draw.
    glUseProgram(f->program);
    for (int pass = 0; pass < 3; ++pass) {
        glBindFramebuffer(GL_FRAMEBUFFER, pass < 2 ? f->pass_fbos[pass] : 0);
        glViewport(0, 0, pass < 2 ? 128 : f->width, pass < 2 ? 64 : f->height);
        if (pass == 0) {
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        glBindTexture(GL_TEXTURE_2D, pass ? f->pass_textures[pass - 1] : 0);
        glUniform1i(f->pass_uniform, pass);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    if (eglSwapBuffers(f->display, f->surface) != EGL_TRUE) LOGE("Draw scope fixture eglSwapBuffers failed");
    ++f->frame_count;
    f->draw_count += 3;
    ++f->swap_count;
}

bool initialize_texture_batch(Fixture* f) {
    const char* vertex = R"(#version 300 es
out highp vec2 v_uv;
void main() {
    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);
    gl_Position = vec4(p, 0, 1);
    v_uv = p * 0.5 + 0.5;
}
)";
    const std::string fragment = R"(#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_primary;
uniform sampler2D u_alias;
out vec4 color;
void main() {
    color = mix(texture(u_primary, v_uv), texture(u_alias, v_uv), 0.5);
}
)";
    f->program = link_program(vertex, (fragment + "// texture batch left\n").c_str());
    f->batch_second_program = link_program(vertex, (fragment + "// texture batch right\n").c_str());
    if (!f->program || !f->batch_second_program) return false;
    glActiveTexture(GL_TEXTURE0);
    glGenTextures(2, f->batch_textures);
    constexpr GLubyte colors[2][4]{{210, 35, 45, 255}, {25, 165, 55, 255}};
    for (size_t i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, f->batch_textures[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        std::array<GLubyte, 8 * 8 * 4> pixels;
        for (size_t offset = 0; offset < pixels.size(); offset += 4)
            std::copy_n(colors[i], 4, pixels.data() + offset);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    }
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_DITHER);
    return glGetError() == GL_NO_ERROR;
}

void render_texture_batch(Fixture* f) {
    const int half = f->width / 2;
    glActiveTexture(GL_TEXTURE0);
    for (int side = 0; side < 2; ++side) {
        glViewport(side * half, 0, side ? f->width - half : half, f->height);
        glUseProgram(side ? f->batch_second_program : f->program);
        glBindTexture(GL_TEXTURE_2D, f->batch_textures[side]);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    if (eglSwapBuffers(f->display, f->surface) != EGL_TRUE) LOGE("Texture batch fixture eglSwapBuffers failed");
    ++f->frame_count;
    f->draw_count += 2;
    ++f->swap_count;
}

bool initialize_inspection(Fixture* f){
    if (f->inspection_texture_batch) return initialize_texture_batch(f);
    if (f->draw_fbo_fixture) return initialize_draw_fbo(f);
    const char* vertex=R"(#version 300 es
precision highp float;
layout(location=0) in vec3 a_position;
layout(location=1) in vec2 a_offset;
layout(location=2) in vec4 a_color;
layout(location=3) in vec2 a_uv;
uniform mat4 u_transform;
out vec2 v_uv;out vec4 v_color;flat out int v_instance;
void main(){vec3 p=a_position;p.x=p.x*.45+a_offset.x;p.y=p.y*.65+a_offset.y+.05*sin(a_position.x*3.0);p.z=-.3*float(gl_InstanceID);
gl_Position=u_transform*vec4(p,1);v_uv=a_uv;v_color=a_color;v_instance=gl_InstanceID;}
)";
    const char* fragment=R"(#version 300 es
precision highp float;precision highp int;
in vec2 v_uv;in vec4 v_color;flat in int v_instance;
uniform highp sampler2D u_mip;
uniform highp sampler2DArray u_atlas;
uniform highp samplerCube u_cube;
uniform highp sampler3D u_volume;
layout(location=0) out vec4 outColor;
void main(){outColor=.35*textureLod(u_mip,v_uv,0.0)+.2*textureLod(u_atlas,vec3(v_uv,float(v_instance)),0.0)+.2*textureLod(u_cube,vec3(v_uv*2.0-1.0,1),0.0)+.2*textureLod(u_volume,vec3(v_uv,.2+.6*float(v_instance)),0.0)+.05*v_color;}
)";
    if(f->inspection_pipeline){
        std::string v(vertex),p(fragment);v.replace(v.find("300 es"),6,"320 es");p.replace(p.find("300 es"),6,"320 es");
        const auto outputs=v.find("out vec2 v_uv;out vec4 v_color;flat out int v_instance;");v.replace(outputs,std::strlen("out vec2 v_uv;out vec4 v_color;flat out int v_instance;"),"layout(location=0) out vec2 v_uv;layout(location=1) out vec4 v_color;layout(location=2) flat out int v_instance;");
        const auto inputs=p.find("in vec2 v_uv;in vec4 v_color;flat in int v_instance;");p.replace(inputs,std::strlen("in vec2 v_uv;in vec4 v_color;flat in int v_instance;"),"layout(location=0) in vec2 v_uv;layout(location=1) in vec4 v_color;layout(location=2) flat in int v_instance;");
        const auto* vs=v.c_str();const auto* fs=p.c_str();f->inspection_vertex_program=glCreateShaderProgramv(GL_VERTEX_SHADER,1,&vs);f->program=glCreateShaderProgramv(GL_FRAGMENT_SHADER,1,&fs);
        GLint linked=0;glGetProgramiv(f->inspection_vertex_program,GL_LINK_STATUS,&linked);if(!linked)return false;glGetProgramiv(f->program,GL_LINK_STATUS,&linked);if(!linked)return false;
        glGenProgramPipelines(1,&f->inspection_program_pipeline);glBindProgramPipeline(f->inspection_program_pipeline);glUseProgramStages(f->inspection_program_pipeline,GL_VERTEX_SHADER_BIT,f->inspection_vertex_program);glUseProgramStages(f->inspection_program_pipeline,GL_FRAGMENT_SHADER_BIT,f->program);glUseProgram(0);
        glValidateProgramPipeline(f->inspection_program_pipeline);GLint valid=0;glGetProgramPipelineiv(f->inspection_program_pipeline,GL_VALIDATE_STATUS,&valid);LOGI("Inspection separate pipeline: pipeline=%u VS=%u FS=%u valid=%d",f->inspection_program_pipeline,f->inspection_vertex_program,f->program,valid);if(!valid)return false;
    }else{
        const auto vs=compile_shader(GL_VERTEX_SHADER,vertex),fs=compile_shader(GL_FRAGMENT_SHADER,fragment);if(!vs||!fs)return false;
        f->program=glCreateProgram();glAttachShader(f->program,vs);glAttachShader(f->program,fs);glLinkProgram(f->program);glDeleteShader(vs);glDeleteShader(fs);GLint linked=0;glGetProgramiv(f->program,GL_LINK_STATUS,&linked);if(!linked)return false;
    }
    struct Vertex{GLshort position[4];GLubyte color[4];GLushort uv[2];};
    const Vertex vertices[]{ {{-32767,-32767,0,32767},{255,0,0,255},{0,0}},{{32767,-32767,0,32767},{0,255,0,255},{0x3c00,0}},
        {{32767,32767,0,32767},{0,0,255,255},{0x3c00,0x3c00}},{{-32767,32767,0,32767},{255,255,255,255},{0,0x3c00}},
        {{32767,32767,0,32767},{0,0,255,255},{0x3c00,0x3c00}},{{-32767,-32767,0,32767},{255,0,0,255},{0,0}} };
    const GLushort indices[]{0,1,2,2,3,0};const GLfloat offsets[]{-.32f,0,.32f,.05f};
    glGenVertexArrays(1,&f->inspection_vao);glBindVertexArray(f->inspection_vao);glGenBuffers(1,&f->vertex_buffer);glBindBuffer(GL_ARRAY_BUFFER,f->vertex_buffer);glBufferData(GL_ARRAY_BUFFER,f->inspection_multidraw?sizeof(vertices):4*sizeof(Vertex),vertices,GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);glVertexAttribPointer(0,3,GL_SHORT,GL_TRUE,sizeof(Vertex),reinterpret_cast<const void*>(offsetof(Vertex,position)));
    glEnableVertexAttribArray(2);glVertexAttribPointer(2,4,GL_UNSIGNED_BYTE,GL_TRUE,sizeof(Vertex),reinterpret_cast<const void*>(offsetof(Vertex,color)));
    glEnableVertexAttribArray(3);glVertexAttribPointer(3,2,GL_HALF_FLOAT,GL_FALSE,sizeof(Vertex),reinterpret_cast<const void*>(offsetof(Vertex,uv)));
    glGenBuffers(1,&f->inspection_instances);glBindBuffer(GL_ARRAY_BUFFER,f->inspection_instances);glBufferData(GL_ARRAY_BUFFER,sizeof(offsets),offsets,GL_STATIC_DRAW);
    glEnableVertexAttribArray(1);glVertexAttribPointer(1,2,GL_FLOAT,GL_FALSE,2*sizeof(GLfloat),nullptr);glVertexAttribDivisor(1,1);
    glGenBuffers(1,&f->inspection_index);glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,f->inspection_index);glBufferData(GL_ELEMENT_ARRAY_BUFFER,sizeof(indices),indices,GL_STATIC_DRAW);
    const GLfloat transform[]{.9f,0,0,0, 0,.8f,0,0, 0,0,1,0, 0,0,0,1};
    if(f->inspection_pipeline)glProgramUniformMatrix4fv(f->inspection_vertex_program,glGetUniformLocation(f->inspection_vertex_program,"u_transform"),1,GL_FALSE,transform);
    else{glUseProgram(f->program);glUniformMatrix4fv(glGetUniformLocation(f->program,"u_transform"),1,GL_FALSE,transform);}
    if(f->inspection_multidraw){
        GLint extensions=0;glGetIntegerv(GL_NUM_EXTENSIONS,&extensions);bool indirect=false,direct=false,geometry=false,separable=false;
        for(GLint i=0;i<extensions;++i){const auto* name=reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS,i));if(!name)continue;
            indirect|=std::strcmp(name,"GL_EXT_multi_draw_indirect")==0;direct|=std::strcmp(name,"GL_EXT_multi_draw_arrays")==0;
            geometry|=std::strcmp(name,"GL_EXT_geometry_shader")==0;separable|=std::strcmp(name,"GL_EXT_separate_shader_objects")==0;}
        LOGI("Inspection extensions: multi-indirect=%d multi-arrays=%d geometry=%d separable=%d",indirect,direct,geometry,separable);
        f->inspection_native_multi=f->inspection_multi_direct?direct:indirect;
        if(!f->inspection_native_multi)LOGI("Recording real single-draw reference calls; unsupported non-null multi entry points are not used");
        if(f->inspection_multi_direct){f->inspection_direct=reinterpret_cast<decltype(f->inspection_direct)>(eglGetProcAddress("glMultiDrawArraysEXT"));if(!f->inspection_direct)return false;}
        else{
            f->inspection_multi=reinterpret_cast<decltype(f->inspection_multi)>(eglGetProcAddress("glMultiDrawArraysIndirectEXT"));if(!f->inspection_multi)return false;
            const char* compute=R"(#version 310 es
layout(local_size_x=1) in;
layout(std430,binding=0) buffer Commands {uvec4 commands[];};
void main(){commands[0]=uvec4(3,1,0,0);commands[1]=uvec4(3,1,3,0);}
)";
            const auto shader=compile_shader(GL_COMPUTE_SHADER,compute);if(!shader)return false;f->inspection_compute=glCreateProgram();glAttachShader(f->inspection_compute,shader);glLinkProgram(f->inspection_compute);glDeleteShader(shader);
            GLint okay=0;glGetProgramiv(f->inspection_compute,GL_LINK_STATUS,&okay);if(!okay)return false;
            const GLuint empty[8]{};glGenBuffers(1,&f->inspection_commands);glBindBuffer(GL_DRAW_INDIRECT_BUFFER,f->inspection_commands);glBufferData(GL_DRAW_INDIRECT_BUFFER,sizeof(empty),empty,GL_DYNAMIC_DRAW);
        }
    }
    glGenTextures(4,f->inspection_textures);
    const GLenum targets[]{GL_TEXTURE_2D,GL_TEXTURE_2D_ARRAY,GL_TEXTURE_CUBE_MAP,GL_TEXTURE_3D};const char* names[]{"u_mip","u_atlas","u_cube","u_volume"};
    for(int unit=0;unit<4;++unit){
        const auto target=targets[unit];glActiveTexture(GL_TEXTURE0+unit);glBindTexture(target,f->inspection_textures[unit]);glTexParameteri(target,GL_TEXTURE_MIN_FILTER,GL_NEAREST_MIPMAP_NEAREST);glTexParameteri(target,GL_TEXTURE_MAG_FILTER,GL_NEAREST);glTexParameteri(target,GL_TEXTURE_MAX_LEVEL,2);
        glTexParameteri(target,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);glTexParameteri(target,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
        const bool astc = unit == 0 && f->inspection_astc;
        if(astc)upload_inspection_astc(f->inspection_texture_replace?2048:512,f->inspection_texture_replace?1024:256);
        else if(unit==0)glTexStorage2D(target,3,GL_RGBA8,16,8);else if(unit==1)glTexStorage3D(target,3,GL_RGBA8,16,8,2);
        for(int mip=0;!astc&&mip<3;++mip){const int width=(unit<2?16:8)>>mip,height=(unit<2?8:unit==2?8:4)>>mip;
            const int depth=unit==1?2:unit==3?4>>mip:1;const int faces=unit==2?6:1;
            for(int face=0;face<faces;++face){std::vector<GLubyte> pixels(size_t(width)*height*depth*4);
                for(int z=0;z<depth;++z)for(int y=0;y<height;++y)for(int x=0;x<width;++x){const auto at=((size_t(z)*height+y)*width+x)*4;
                    if(unit==0){pixels[at]=mip==0?180+(x&1)*15:30;pixels[at+1]=mip==1?180+(x&1)*15:20;pixels[at+2]=mip==2?190+(y&1)*15:40;}
                    else if(unit==1){pixels[at]=20+z*90;pixels[at+1]=40+mip*60;pixels[at+2]=60+(x&1)*20;}
                    else if(unit==2){const int palette[6][3]={{1,0,0},{0,1,0},{0,0,1},{0,1,1},{1,0,1},{1,1,0}};for(int c=0;c<3;++c)pixels[at+c]=palette[face][c]*(255-60*mip);}
                    else{pixels[at]=30+z*40;pixels[at+1]=50+mip*50;pixels[at+2]=70+(x&1)*10;}
                    pixels[at+3]=255;
                }
                if(unit==1)glTexSubImage3D(target,mip,0,0,0,width,height,depth,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());
                else if(unit==3)glTexImage3D(target,mip,GL_RGBA8,width,height,depth,0,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());
                else if(unit==2)glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X+face,mip,GL_RGBA8,width,height,0,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());
                else glTexSubImage2D(unit==2?GL_TEXTURE_CUBE_MAP_POSITIVE_X+face:target,mip,0,0,width,height,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());
            }
        }
        if(unit==0)glTexParameteri(target,GL_TEXTURE_BASE_LEVEL,1); // Nonzero sampling base tests absolute mip addressing.
        if(f->inspection_pipeline)glProgramUniform1i(f->program,glGetUniformLocation(f->program,names[unit]),unit);else glUniform1i(glGetUniformLocation(f->program,names[unit]),unit);
    }
    glGenFramebuffers(1,&f->inspection_fbo);glBindFramebuffer(GL_FRAMEBUFFER,f->inspection_fbo);
    glGenTextures(1,&f->inspection_color);glBindTexture(GL_TEXTURE_2D,f->inspection_color);glTexStorage2D(GL_TEXTURE_2D,1,GL_RGBA8,256,128);glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,f->inspection_color,0);
    glGenTextures(1,&f->inspection_depth);glBindTexture(GL_TEXTURE_2D,f->inspection_depth);glTexStorage2D(GL_TEXTURE_2D,1,GL_DEPTH_COMPONENT24,256,128);glFramebufferTexture2D(GL_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_TEXTURE_2D,f->inspection_depth,0);
    if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE)return false;
    // Restore all four sampler bindings after allocating the attachments.
    for(int unit=0;unit<4;++unit){glActiveTexture(GL_TEXTURE0+unit);glBindTexture(targets[unit],f->inspection_textures[unit]);}
    const auto error=glGetError();LOGI("Inspection setup: indexed6 x instance2, texture mips/layers/faces/slices; GL error=0x%x",error);return error==GL_NO_ERROR;
}

void render_inspection(Fixture* f){
    if (f->inspection_texture_batch) { render_texture_batch(f); return; }
    if (f->draw_fbo_fixture) { render_draw_fbo(f); return; }
    glBindFramebuffer(GL_FRAMEBUFFER,f->inspection_fbo);glViewport(0,0,256,128);glDisable(GL_BLEND);glDisable(GL_SCISSOR_TEST);glDisable(GL_CULL_FACE);glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LESS);glDepthMask(GL_TRUE);
    glClearColor(.02f,.03f,.04f,1);glClearDepthf(1);glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT);
    if(f->inspection_occluded){glEnable(GL_SCISSOR_TEST);glScissor(80,32,64,64);glClearDepthf(.25f);glClear(GL_DEPTH_BUFFER_BIT);glClearDepthf(1);glDisable(GL_SCISSOR_TEST);}
    if(f->inspection_pipeline){glUseProgram(0);glBindProgramPipeline(f->inspection_program_pipeline);}else glUseProgram(f->program);glBindVertexArray(f->inspection_vao);
    if(f->inspection_multidraw){
        if(f->inspection_multi_direct){const GLint first[]{0,3};const GLsizei counts[]{3,3};if(f->inspection_native_multi)f->inspection_direct(GL_TRIANGLES,first,counts,2);else for(int i=0;i<2;++i)glDrawArrays(GL_TRIANGLES,first[i],counts[i]);}
        else{glUseProgram(f->inspection_compute);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,0,f->inspection_commands);glDispatchCompute(1,1,1);glMemoryBarrier(GL_COMMAND_BARRIER_BIT);glUseProgram(f->program);glBindBuffer(GL_DRAW_INDIRECT_BUFFER,f->inspection_commands);
            if(f->inspection_native_multi)f->inspection_multi(GL_TRIANGLES,nullptr,2,0);else for(int i=0;i<2;++i)glDrawArraysIndirect(GL_TRIANGLES,reinterpret_cast<const void*>(uintptr_t(i*16)));}
    }else glDrawElementsInstanced(GL_TRIANGLES,6,GL_UNSIGNED_SHORT,nullptr,2);
    if(f->inspection_multidraw){const auto error=glGetError();if(error!=GL_NO_ERROR)LOGE("Inspection multi-draw GL error: 0x%x",error);}
    glBindFramebuffer(GL_READ_FRAMEBUFFER,f->inspection_fbo);glBindFramebuffer(GL_DRAW_FRAMEBUFFER,0);glBlitFramebuffer(0,0,256,128,0,0,f->width,f->height,GL_COLOR_BUFFER_BIT,GL_NEAREST);glBindFramebuffer(GL_FRAMEBUFFER,0);
    if(!eglSwapBuffers(f->display,f->surface))LOGE("Inspection eglSwapBuffers failed: 0x%x",eglGetError());++f->frame_count;f->draw_count+=1;++f->swap_count;
}
