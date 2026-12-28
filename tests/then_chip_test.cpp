/* Following Turn chip (#232): CMD_THEN decoding, baked font coverage and
 * chip geometry/fade, with the GL overlay calls recorded instead of drawn. */
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "then_chip.h"
#include "then_font.h"
#include "render.h"

static int failures;
#define CHECK(c) do { if(!(c)) { std::fprintf(stderr,"FAIL %s:%d %s\n",__FILE__,__LINE__,#c); ++failures; } } while(0)

struct Call { int count; float r,g,b,a,lo[2],hi[2]; bool finite; };
static Call calls[32];
static int ncalls, overlays_open;
extern "C" {
void render_begin_overlay(cr_rect_t) { ++overlays_open; }
void render_end_overlay(void) { --overlays_open; }
void render_overlay_cutout(cr_rect_t,float,float,float) {}
void render_overlay_mesh(const float *xy,int count,float x,float y,float r,float g,float b,float a) {
    if(ncalls>=32)return;
    Call &c=calls[ncalls++];
    c={count,r,g,b,a,{1e9f,1e9f},{-1e9f,-1e9f},true};
    for(int i=0;i<count*2;++i) {
        float v=xy[i]+(i%2?y:x);
        if(!std::isfinite(v))c.finite=false;
        c.lo[i%2]=std::fmin(c.lo[i%2],v);c.hi[i%2]=std::fmax(c.hi[i%2],v);
    }
}
}

static void payload(uint8_t *p,int state,int dir,int kind,int corner,const char *text,int lht=0) {
    std::memset(p,0,46);
    p[0]=(uint8_t)state;p[1]=(uint8_t)(int8_t)dir;p[2]=(uint8_t)kind;p[3]=(uint8_t)corner;
    size_t n=std::strlen(text);p[4]=(uint8_t)n;std::memcpy(p+5,text,n<41?n:41);p[21]=(uint8_t)lht;
}

static void decoding() {
    uint8_t p[46];cr_then_t t;
    payload(p,1,-2,CR_THEN_ARROW,CR_THEN_LEFT,"0.3 mi");
    CHECK(cr_then_decode(p,&t)==1);
    CHECK(t.state==CR_THEN_FAR && t.direction==-2 && t.kind==CR_THEN_ARROW && t.corner==CR_THEN_LEFT);
    CHECK(!std::strcmp(t.text,"0.3 mi") && t.left_hand==0);

    std::memset(p,0,sizeof(p));
    CHECK(cr_then_decode(p,&t)==0 && t.state==CR_THEN_HIDDEN);       // Java HIDDEN packet
    CHECK(cr_then_decode(nullptr,&t)==0);
    const int bad[][4]={{3,0,0,0},{255,0,0,0},{1,0,3,0},{1,0,0,2},{1,5,0,0},{1,-5,0,0},{2,-128,1,1}};
    for(const auto &b : bad) {
        payload(p,b[0],b[1],b[2],b[3],"1 km");
        CHECK(cr_then_decode(p,&t)==0 && t.state==CR_THEN_HIDDEN && t.text[0]==0);
    }
    payload(p,2,1,CR_THEN_ARROW,1,"2,4 km");                            // comma: drop the text only
    CHECK(cr_then_decode(p,&t)==1 && t.state==CR_THEN_CLOSE && t.text[0]==0);
    payload(p,2,1,CR_THEN_ARROW,1,"12 mi");p[4]=17;                     // too long
    CHECK(cr_then_decode(p,&t)==1 && t.text[0]==0);
    payload(p,1,0,CR_THEN_ARROW,1,"9999999999999999");
    CHECK(cr_then_decode(p,&t)==1 && std::strlen(t.text)==16);
    payload(p,1,3,CR_THEN_ARRIVAL,0,"2.5 km",1);
    CHECK(cr_then_decode(p,&t)==1 && t.direction==0 && t.left_hand==0);  // arrival: no direction
    payload(p,1,2,CR_THEN_ROUNDABOUT,0,"400 m",1);
    CHECK(cr_then_decode(p,&t)==1 && t.left_hand==1);
    payload(p,1,2,CR_THEN_ARROW,0,"400 m",1);
    CHECK(cr_then_decode(p,&t)==1 && t.left_hand==0);                   // only roundabouts circulate
}

static void font() {
    const char accepted[]="0123456789 .kmi";
    for(const char *c=accepted;*c;++c) {
        CHECK(cr_then_text_glyph(*c));
        const cr_then_font_glyph_t *g=nullptr;
        for(int i=0;i<CR_THEN_FONT_GLYPHS;++i)if(cr_then_font_glyphs[i].ch==*c)g=&cr_then_font_glyphs[i];
        CHECK(g && g->advance>0 && g->first+g->count<=CR_THEN_FONT_RECTS);
        CHECK(g && (*c==' ' || g->count>0) && g->count<=80);
    }
    for(int c=1;c<128;++c)
        if(!std::strchr(accepted,c))CHECK(!cr_then_text_glyph((char)c));
    for(int i=0;i<CR_THEN_FONT_RECTS;++i)CHECK(cr_then_font_rects[i].w>0 && cr_then_font_rects[i].h>0);
}

static cr_then_t make(int state,int dir,int kind,int corner,const char *text,int lht=0) {
    uint8_t p[46];cr_then_t t;payload(p,state,dir,kind,corner,text,lht);cr_then_decode(p,&t);return t;
}
static void draw(cr_then_chip_t *chip,cr_rect_t visible,double now) {
    ncalls=0;cr_then_chip_draw(chip,visible,now);CHECK(overlays_open==0);
}
static void bounds(float lo[2],float hi[2]) {
    lo[0]=lo[1]=1e9f;hi[0]=hi[1]=-1e9f;
    for(int i=0;i<ncalls;++i) {
        CHECK(calls[i].count%3==0 && calls[i].finite);
        if(!calls[i].count)continue;
        for(int k=0;k<2;++k) {lo[k]=std::fmin(lo[k],calls[i].lo[k]);hi[k]=std::fmax(hi[k],calls[i].hi[k]);}
    }
}

static void geometry() {
    const cr_rect_t full={0,0,328,180},popup={59,27,210,153};
    cr_then_chip_t *chip=cr_then_chip_create();
    CHECK(chip);
    for(int kind=0;kind<=2;++kind)for(int dir=-4;dir<=4;++dir)for(int lht=0;lht<=1;++lht)
        for(int corner=0;corner<=1;++corner) {
            const char *text[]={"0.3 mi","12 mi","350 m","2.5 km","",
                                "8888888888888888"};
            for(const char *s : text) {
                cr_then_t t=make(2,dir,kind,corner,s,lht);
                cr_then_chip_clear(chip);
                CHECK(cr_then_chip_update(chip,&t,0)==1);
                float w,h;cr_then_chip_size(&t,&w,&h);
                CHECK(h==22 && w>=22 && w<=328);
                for(const cr_rect_t &v : {full,popup}) {
                    draw(chip,v,1);
                    if(w+10>v.w) {CHECK(ncalls==0);continue;}
                    CHECK(ncalls==5);
                    float lo[2],hi[2];bounds(lo,hi);
                    float x=corner==CR_THEN_LEFT?v.x+5:v.x+v.w-5-w;
                    CHECK(lo[0]>=x-.01f && hi[0]<=x+w+.01f);          // nothing leaks out of the card
                    CHECK(lo[1]>=v.y+5-.01f && hi[1]<=v.y+5+h+.01f);
                    CHECK(std::fabs(calls[1].lo[0]-x)<.01f && std::fabs(calls[1].hi[0]-(x+w))<.01f);
                    // The icon keeps the padding inside the outline.
                    CHECK(calls[3].lo[0]>=x+5.9f && calls[3].lo[1]>=v.y+5+1.25f
                          && calls[3].hi[1]<=v.y+5+h-1.25f);
                    if(*s && s[0]=='8') {                               // every rect of 16 glyphs drawn
                        const cr_then_font_glyph_t *g=nullptr;
                        for(int i=0;i<CR_THEN_FONT_GLYPHS;++i)if(cr_then_font_glyphs[i].ch=='8')g=&cr_then_font_glyphs[i];
                        CHECK(g && calls[4].count==16*g->count*6);
                    }
                }
            }
        }

    // Colour: close is the lane-guidance cyan, far is grey.
    cr_then_t far=make(1,2,0,1,"12 mi"),close=make(2,2,0,1,"12 mi");
    cr_then_chip_clear(chip);cr_then_chip_update(chip,&close,0);draw(chip,full,1);
    CHECK(calls[1].r==0 && calls[1].b>.9f && calls[3].r==0);
    CHECK(cr_then_chip_update(chip,&far,1)==1);                        // instant swap, no fade
    CHECK(!cr_then_chip_animating(chip,1));
    draw(chip,full,1);
    CHECK(calls[1].r==calls[1].g && calls[1].r>0 && calls[3].r==calls[3].b);
    CHECK(cr_then_chip_update(chip,&far,2)==0);
    cr_then_chip_destroy(chip);
}

static void fades() {
    const cr_rect_t full={0,0,328,180};
    cr_then_chip_t *chip=cr_then_chip_create();
    cr_then_t t=make(1,-2,0,0,"0.3 mi"),hidden=make(0,0,0,0,"");
    CHECK(cr_then_chip_update(chip,&hidden,0)==0);                     // nothing to hide
    draw(chip,full,0);CHECK(ncalls==0);
    CHECK(cr_then_chip_update(chip,&t,10)==1);
    CHECK(cr_then_chip_animating(chip,10.1));
    draw(chip,full,10);CHECK(ncalls==0);                               // alpha 0 at the start
    draw(chip,full,10.125);CHECK(ncalls==5 && calls[4].a>0 && calls[4].a<1);
    CHECK(!cr_then_chip_animating(chip,10.25));
    draw(chip,full,10.3);CHECK(ncalls==5 && calls[4].a==1);
    CHECK(cr_then_chip_update(chip,&hidden,11)==1);                    // fades out with the old content
    CHECK(cr_then_chip_update(chip,&hidden,11.1)==0);
    draw(chip,full,11.1);CHECK(ncalls==5 && calls[4].a<1 && calls[4].count>0);
    draw(chip,full,11.3);CHECK(ncalls==0);
    CHECK(!cr_then_chip_animating(chip,11.3));
    CHECK(cr_then_chip_update(chip,&t,12)==1);
    cr_then_chip_clear(chip);                                          // CLEAR: gone at once
    draw(chip,full,12.3);CHECK(ncalls==0);
    CHECK(!cr_then_chip_animating(chip,12.1));
    CHECK(cr_then_chip_update(nullptr,&t,0)==0);
    cr_then_chip_draw(nullptr,full,0);cr_then_chip_clear(nullptr);cr_then_chip_destroy(nullptr);
    cr_then_chip_destroy(chip);
}

/* Fake route: blocks any rect whose left edge is left of the screen middle
 * (left corner), the right corner, or rects wider than the icon-only card. */
struct Blocker {bool left,right,wide;int calls;float last[4];};
static int blocker(void *ctx,const float r[4]) {
    Blocker *b=static_cast<Blocker *>(ctx);++b->calls;std::memcpy(b->last,r,sizeof(b->last));
    bool left=r[0]+r[2]<328;
    if(b->wide && r[2]-r[0]>22+6+.01f)return 1;
    return left?b->left:b->right;
}
static void placement() {
    const cr_rect_t popup={59,27,210,153};
    cr_then_chip_t *chip=cr_then_chip_create();
    CHECK(cr_then_chip_place(chip,popup,nullptr,nullptr)==-1);                 // nothing shown
    cr_then_t t=make(CR_THEN_CLOSE,-2,CR_THEN_ARROW,CR_THEN_RIGHT,"0.3 mi");
    cr_then_chip_update(chip,&t,1);
    float w,h;cr_then_chip_size(&t,&w,&h);
    CHECK(cr_then_chip_place(chip,popup,nullptr,nullptr)==CR_THEN_RIGHT);      // no scene: Java's
    Blocker b={false,false,false,0,{0}};
    CHECK(cr_then_chip_place(chip,popup,blocker,&b)==CR_THEN_RIGHT && b.calls==1);
    CHECK(std::fabs(b.last[0]-(59+210-5-w-3))<.01f && std::fabs(b.last[1]-(27+5-3))<.01f
          && std::fabs(b.last[2]-(59+210-5+3))<.01f && std::fabs(b.last[3]-(27+5+h+3))<.01f);
    float lo[2],hi[2];
    draw(chip,popup,2);bounds(lo,hi);CHECK(hi[0]>59+210-5-.01f && lo[0]>59+210-5-w-.01f);
    b={true,false,false,0,{0}};
    CHECK(cr_then_chip_place(chip,popup,blocker,&b)==CR_THEN_RIGHT);          // other side irrelevant
    b={false,true,false,0,{0}};
    CHECK(cr_then_chip_place(chip,popup,blocker,&b)==CR_THEN_LEFT && b.calls==2);
    draw(chip,popup,2);bounds(lo,hi);CHECK(lo[0]>=59+5-.01f && hi[0]<=59+5+w+.01f);
    b={false,false,true,0,{0}};                                                // text too wide
    CHECK(cr_then_chip_place(chip,popup,blocker,&b)==CR_THEN_RIGHT+2 && b.calls==3);
    draw(chip,popup,2);bounds(lo,hi);
    CHECK(hi[0]<=59+210-5+.01f && lo[0]>=59+210-5-22-.01f);                    // square, right corner
    int labels=0;for(int i=0;i<ncalls;++i)if(calls[i].r>.8f && calls[i].g>.8f && calls[i].b>.8f)++labels;
    CHECK(labels==0);                                                          // no text drawn
    b={false,true,true,0,{0}};
    CHECK(cr_then_chip_place(chip,popup,blocker,&b)==CR_THEN_LEFT+2 && b.calls==4);
    b={true,true,false,0,{0}};
    CHECK(cr_then_chip_place(chip,popup,blocker,&b)==-1 && b.calls==4);       // everything covered
    draw(chip,popup,2);CHECK(ncalls==0);
    CHECK(cr_then_chip_place(chip,popup,nullptr,nullptr)==CR_THEN_RIGHT);
    draw(chip,popup,2);CHECK(ncalls>0);                                        // a scene change restores it
    cr_then_t icon=make(CR_THEN_CLOSE,0,CR_THEN_ARRIVAL,CR_THEN_RIGHT,"");
    cr_then_chip_update(chip,&icon,3);
    b={false,true,false,0,{0}};
    CHECK(cr_then_chip_place(chip,popup,blocker,&b)==CR_THEN_LEFT && b.calls==2);
    b={true,true,false,0,{0}};
    CHECK(cr_then_chip_place(chip,popup,blocker,&b)==-1 && b.calls==2);       // no text: no second pass
    const cr_rect_t tiny={0,0,20,20};
    CHECK(cr_then_chip_place(chip,tiny,blocker,&b)==-1);
    CHECK(cr_then_chip_place(nullptr,popup,blocker,&b)==-1);
    cr_then_chip_destroy(chip);
}

int main() {
    decoding();
    font();
    geometry();
    fades();
    placement();
    if(failures) {std::fprintf(stderr,"then_chip_test: %d failure(s)\n",failures);return 1;}
    std::printf("then_chip_test: OK\n");
    return 0;
}
