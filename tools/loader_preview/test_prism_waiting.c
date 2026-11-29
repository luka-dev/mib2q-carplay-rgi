/* Compare the production bounded waiting draw with a full-panel reference draw
 * on a real GL driver, across every VC layout and several animation phases. */
#define GL_SILENCE_DEPRECATION
#include <GLFW/glfw3.h>
#include <OpenGL/gl.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../altscreen_render/loader/prism_waiting.h"
#include "../../altscreen_render/loader/prism_baked.h"

static GLuint program(const char *fragment) {
    const char *vertex="#version 120\nvoid main(){gl_Position=gl_Vertex;}";
    const char *sources[2]={vertex,fragment};
    GLuint stages[2]={glCreateShader(GL_VERTEX_SHADER),glCreateShader(GL_FRAGMENT_SHADER)};
    for(int i=0;i<2;i++) {
        GLint ok=0;
        glShaderSource(stages[i],1,&sources[i],NULL);glCompileShader(stages[i]);
        glGetShaderiv(stages[i],GL_COMPILE_STATUS,&ok);
        if(!ok) { char log[2048];glGetShaderInfoLog(stages[i],sizeof(log),NULL,log);fprintf(stderr,"%s\n",log); }
        assert(ok);
    }
    GLuint p=glCreateProgram();
    glAttachShader(p,stages[0]);glAttachShader(p,stages[1]);glLinkProgram(p);
    GLint ok;glGetProgramiv(p,GL_LINK_STATUS,&ok);assert(ok);
    glDeleteShader(stages[0]);glDeleteShader(stages[1]);
    glUseProgram(p);
    glUniform1i(glGetUniformLocation(p,"uMaterial"),0);
    glUniform1i(glGetUniformLocation(p,"uSig"),1);
    const float raster[4]={0,0,PRISM_WIDTH,PRISM_HEIGHT};
    glUniform4fv(glGetUniformLocation(p,"uRaster"),1,raster);
    glUniform2f(glGetUniformLocation(p,"iRes"),PRISM_WIDTH,PRISM_HEIGHT);
    return p;
}
static GLuint upload(GLenum unit,const unsigned char *bytes,size_t size) {
    int w,h;unsigned char *rgba=prism_decode_png(bytes,size,&w,&h);assert(rgba);
    GLuint id;glActiveTexture(unit);glGenTextures(1,&id);glBindTexture(GL_TEXTURE_2D,id);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,rgba);
    prism_free_image(rgba);return id;
}
static void draw(GLuint p,const prism_layout_t *layout,float time,int bounded,unsigned char *pixels) {
    glUseProgram(p);
    glUniform4fv(glGetUniformLocation(p,"uContent"),1,layout->content);
    glUniform4fv(glGetUniformLocation(p,"uLogoRect"),1,layout->logo);
    glUniform4fv(glGetUniformLocation(p,"uSigRect"),1,layout->signature);
    glUniform1f(glGetUniformLocation(p,"iTime"),time);
    glClearColor(0,0,0,1);glClear(GL_COLOR_BUFFER_BIT);
    if(bounded) {
        float vertices[24];prism_waiting_vertices(layout,vertices);
        glBegin(GL_TRIANGLES);
        for(int i=0;i<12;i++) glVertex2fv(vertices+i*2);
        glEnd();
    } else {
        glBegin(GL_QUADS);glVertex2f(-1,-1);glVertex2f(1,-1);glVertex2f(1,1);glVertex2f(-1,1);glEnd();
    }
    glReadPixels(0,0,PRISM_WIDTH,PRISM_HEIGHT,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
    assert(glGetError()==GL_NO_ERROR);
}
/* Panel-pixel design targets, independent of the layout implementation. */
static void check_logo_layout(const prism_layout_t *layout,int view,int style,int signed_logo) {
    int compact=view==LOADER_VIEW_SMALLSCREEN;
    float size=compact ? 127 : 157;
    float cx=compact && style==LOADER_STYLE_SPORT ? 270 : 720;
    float cy=compact ? (signed_logo ? 248 : 261) : (signed_logo ? 227 : 242);
    assert(fabsf(layout->logo[2]-size)<1 && fabsf(layout->logo[3]-size)<1);
    assert(fabsf(layout->logo[0]+layout->logo[2]/2-cx)<1);
    assert(fabsf(layout->logo[1]+layout->logo[3]/2-cy)<1);
}

/* Sample the body away from the animated rim and the caption. */
static unsigned body_brightness(const unsigned char *pixels,const prism_layout_t *layout) {
    int cx=(int)(layout->logo[0]+layout->logo[2]/2);
    int cy=(int)(layout->logo[1]+layout->logo[3]/2);
    unsigned sum=0;
    for(int y=cy-5;y<=cy+5;y++) for(int x=cx-5;x<=cx+5;x++) {
        const unsigned char *rgb=pixels+4*((PRISM_HEIGHT-1-y)*PRISM_WIDTH+x);
        sum+=rgb[0]+rgb[1]+rgb[2];
    }
    return sum;
}

int main(void) {
    assert(glfwInit());glfwWindowHint(GLFW_VISIBLE,GL_FALSE);
    glfwWindowHint(GLFW_COCOA_RETINA_FRAMEBUFFER,GL_FALSE);
    GLFWwindow *win=glfwCreateWindow(PRISM_WIDTH,PRISM_HEIGHT,"PRISM waiting check",NULL,NULL);assert(win);
    glfwMakeContextCurrent(win);glViewport(0,0,PRISM_WIDTH,PRISM_HEIGHT);
    glDisable(GL_BLEND);glDisable(GL_DITHER);
    GLuint waiting=program(PRISM_WAITING_DESKTOP);
    GLint uniforms;glGetProgramiv(waiting,GL_ACTIVE_UNIFORMS,&uniforms);
    assert(uniforms==8); /* resolution, time, raster, three rectangles and two art samplers */
    GLuint material=upload(GL_TEXTURE0,PRISM_MATERIAL_PNG,sizeof(PRISM_MATERIAL_PNG));
    GLuint signature=upload(GL_TEXTURE1,PRISM_SIGNATURE_PNG,sizeof(PRISM_SIGNATURE_PNG));
    const size_t bytes=(size_t)PRISM_WIDTH*PRISM_HEIGHT*4;
    unsigned char *a=malloc(bytes),*b=malloc(bytes);assert(a && b);
    const float times[]={0.0f,0.35f,PRISM_START_MS/1000.0f,2.6f,5.0f,23.0f};
    for(int style=0;style<2;style++) for(int view=0;view<2;view++)
    for(int show_signature=0;show_signature<=1;show_signature++) {
        prism_layout_t layout=prism_layout(view,style,PRISM_SIGNATURE_W,PRISM_SIGNATURE_H,show_signature);
        check_logo_layout(&layout,view,style,show_signature);
        float start=PRISM_START_MS/1000.0f;
        draw(waiting,&layout,start,1,a);
        draw(waiting,&layout,start+0.8f,1,b);
        unsigned initial=body_brightness(a,&layout);
        assert(initial>0 && body_brightness(b,&layout)>2*initial);
        prism_layout_t signed_layout=prism_layout(view,style,PRISM_SIGNATURE_W,PRISM_SIGNATURE_H,1);
        float vertices[24],area=0;prism_waiting_vertices(&layout,vertices);
        for(int rect=0;rect<2;rect++) {
            float *v=vertices+12*rect;
            area+=(v[2]-v[0])*(v[5]-v[1])*0.25f;
        }
        assert(area>0 && area<0.15f);
        for(size_t t=0;t<sizeof(times)/sizeof(times[0]);t++) {
            draw(waiting,&layout,times[t],0,a);
            draw(waiting,&layout,times[t],1,b);
            unsigned largest=0,lit=0,signature_lit=0;
            for(size_t i=0;i<bytes;i++) {
                unsigned delta=(unsigned)abs((int)a[i]-(int)b[i]);
                if(delta>largest) largest=delta;
                if(i%4==3) assert(b[i]==255);
                else {
                    if(b[i]>8) ++lit;
                    if(times[t]==0.0f) assert(b[i]==0);
                    int x=(int)(i/4%PRISM_WIDTH), y=PRISM_HEIGHT-1-(int)(i/4/PRISM_WIDTH);
                    const float *sig=signed_layout.signature;
                    /* The centered, unsigned Apple overlaps the top of the signed caption band. */
                    if(y>=layout.logo[1]+layout.logo[3] && x>=sig[0] && x<sig[0]+sig[2]
                       && y>=sig[1] && y<sig[1]+sig[3] && b[i]>40)
                        ++signature_lit;
                    if(x<layout.content[0] || x>=layout.content[0]+layout.content[2] ||
                       y<layout.content[1] || y>=layout.content[1]+layout.content[3]) assert(b[i]==0);
                }
            }
            if(largest>1) fprintf(stderr,"Mismatch style=%d view=%d t=%.2f max=%u\n",style,view,times[t],largest);
            assert(largest<=1);
            if(times[t]>=PRISM_START_MS/1000.0f) assert(lit>100);
            if(times[t]>=2.6f) assert((signature_lit>0)==show_signature);
        }
        printf("PRISM waiting style=%d view=%d: %.2f%% shaded panel, 6 phases match full scene\n",style,view,area*100.0f);
    }
    free(a);free(b);glDeleteProgram(waiting);
    glDeleteTextures(1,&material);glDeleteTextures(1,&signature);
    glfwDestroyWindow(win);glfwTerminate();
    puts("PRISM waiting: same artwork, native resolution, eight artwork uniforms, black margins and opaque clear PASS");
    return 0;
}
