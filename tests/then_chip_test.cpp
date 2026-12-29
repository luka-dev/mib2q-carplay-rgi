/* Following Turn chip (#232): CMD_THEN decoding, baked font coverage and
 * chip geometry/fade, with the GL overlay calls recorded instead of drawn. */
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "then_chip.h"
#include "then_font.h"
#include "joined_rule.h"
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

/* Joined arrow (#232): payload[22..45] and the pair rule (joined_rule.h). */
static void put16(uint8_t *p,int v) { p[0]=(uint8_t)((v>>8)&0xff);p[1]=(uint8_t)(v&0xff); }
static void joined() {
    uint8_t p[46];cr_then_t t;
    payload(p,2,2,CR_THEN_ARROW,CR_THEN_LEFT,"200 m");
    CHECK(cr_then_decode(p,&t)==1 && !t.joined && !t.geometry);          // old JAR: no join
    p[22]=3;put16(p+23,-135);p[25]=3;put16(p+26,-90);put16(p+28,0);put16(p+30,90);
    p[42]=ICON_ROUNDABOUT;p[43]=(uint8_t)(int8_t)-1;p[44]=0x81;p[45]=1;
    CHECK(cr_then_decode(p,&t)==1 && t.joined && t.geometry);
    CHECK(t.exit_angle==-135.0f && t.junction_count==3 && t.junctions[0]==-90.0f && t.junctions[2]==90.0f);
    CHECK(t.icon==ICON_ROUNDABOUT && t.man_direction==-1 && t.has_side && t.driving_side==1 && t.bap_geometry==1);
    p[25]=200;                                                          // count capped at 8
    CHECK(cr_then_decode(p,&t)==1 && t.junction_count==CR_THEN_JOIN_MAX);
    p[45]=7;CHECK(cr_then_decode(p,&t)==1 && t.bap_geometry==1);
    p[0]=0;CHECK(cr_then_decode(p,&t)==0 && !t.joined);                 // hidden: nothing joins

    /* The matrix rows and columns, right-hand traffic: icon, angle, direction. */
    struct K { const char *name; int icon; float angle; int dir; };
    const K first[]={{"straight",ICON_APPROACH,0,0},{"slight right",ICON_TURN,45,0},{"right",ICON_TURN,90,0},
        {"sharp right",ICON_TURN,135,0},{"u-turn",ICON_UTURN,-180,0},{"keep right",ICON_LANE_CHANGE,0,1},
        {"exit right",ICON_EXIT,0,1},{"rab 1st",ICON_ROUNDABOUT,90,0},{"rab straight",ICON_ROUNDABOUT,0,0},
        {"rab 3rd",ICON_ROUNDABOUT,-90,0},{"leave rab",ICON_ROUNDABOUT_EXIT,0,0}};
    const K second[]={{"slight left",ICON_TURN,-45,0},{"slight right",ICON_TURN,45,0},{"left",ICON_TURN,-90,0},
        {"right",ICON_TURN,90,0},{"sharp left",ICON_TURN,-135,0},{"sharp right",ICON_TURN,135,0},
        {"u-turn",ICON_UTURN,-180,0},{"keep left",ICON_LANE_CHANGE,0,-1},{"keep right",ICON_LANE_CHANGE,0,1},
        {"exit left",ICON_EXIT,0,-1},{"exit right",ICON_EXIT,0,1},{"rab 1st",ICON_ROUNDABOUT,90,0},
        {"rab straight",ICON_ROUNDABOUT,0,0},{"rab 3rd",ICON_ROUNDABOUT,-90,0},{"leave rab",ICON_ROUNDABOUT_EXIT,0,0},
        {"arrive left",ICON_ARRIVED,0,-1},{"arrive ahead",ICON_ARRIVED,0,0},{"arrive right",ICON_ARRIVED,0,1}};
    auto make=[](const K &k,bool mirror) {
        maneuver_state_t m;std::memset(&m,0,sizeof(m));
        m.icon=k.icon;m.exit_angle=mirror?-k.angle:k.angle;m.direction=mirror?-k.dir:k.dir;
        m.driving_side=mirror?1:0;
        return m;
    };
    int joined_n=0,refused=0;
    for(const K &a : first) for(const K &b : second) {
        bool want=true;
        if(b.icon==ICON_ROUNDABOUT_EXIT)want=false;
        if(a.icon==ICON_UTURN) {   // right-hand traffic: the U-turn goes left
            bool toward=(b.icon==ICON_TURN && b.angle<0) || b.dir<0;
            if(toward || b.icon==ICON_ROUNDABOUT || b.icon==ICON_UTURN)want=false;
        }
        maneuver_state_t ma=make(a,false),mb=make(b,false);
        bool got=cr_joined_pair_ok(&ma,&mb)!=0;
        if(got!=want)std::fprintf(stderr,"pair %s > %s: got %d\n",a.name,b.name,(int)got);
        CHECK(got==want);
        /* The mirrored pair in left-hand traffic gets the same answer. */
        maneuver_state_t xa=make(a,true),xb=make(b,true);
        CHECK(got==(cr_joined_pair_ok(&xa,&xb)!=0));
        (got?joined_n:refused)++;
    }
    CHECK(joined_n==177 && refused==21);    // 198 pairs: 11 leave roundabout + 10 after the U-turn
    auto m=[](int icon,float angle,int dir=0,int side=0) {
        maneuver_state_t v;std::memset(&v,0,sizeof(v));
        v.icon=icon;v.exit_angle=angle;v.direction=dir;v.driving_side=side;return v;
    };
    maneuver_state_t r90=m(ICON_TURN,90),l160=m(ICON_TURN,-160),r160=m(ICON_TURN,160),r45=m(ICON_TURN,45);
    maneuver_state_t r150=m(ICON_TURN,150),hr=m(ICON_TURN,135),l90=m(ICON_TURN,-90);
    CHECK(!cr_joined_pair_ok(&r90,&l160) && !cr_joined_pair_ok(&r160,&r45));   // past 150 degrees
    CHECK(cr_joined_pair_ok(&r150,&r45) && cr_joined_pair_ok(&hr,&l90) && cr_joined_pair_ok(&hr,&hr));
    maneuver_state_t arr=m(ICON_ARRIVED,0),none=m(ICON_NONE,0),bad=m(ICON_COUNT,0),nan=m(ICON_TURN,NAN);
    CHECK(!cr_joined_pair_ok(&arr,&r90) && !cr_joined_pair_ok(&none,&r90));
    CHECK(!cr_joined_pair_ok(&r90,&none) && !cr_joined_pair_ok(&r90,&bad) && !cr_joined_pair_ok(&nan,&r90));
    CHECK(!cr_joined_pair_ok(nullptr,&r90) && !cr_joined_pair_ok(&r90,nullptr));
    maneuver_state_t u_right=m(ICON_UTURN,180,1),u_lht=m(ICON_UTURN,180,0,1);   // explicit / LHT: right
    CHECK(!cr_joined_pair_ok(&u_right,&r90) && cr_joined_pair_ok(&u_right,&l90));
    CHECK(!cr_joined_pair_ok(&u_lht,&r90) && cr_joined_pair_ok(&u_lht,&l90));

    /* Second-junction roads after a first maneuver that doubles back. */
    float roads[4]={90,0,-90,180};
    CHECK(cr_joined_prune_second(&hr,&l90,roads,4)==3 && roads[0]==0 && roads[1]==-90 && roads[2]==180);
    float roads2[3]={-90,0,45};
    CHECK(cr_joined_prune_second(&hr,&r90,roads2,3)==2 && roads2[0]==0 && roads2[1]==45);
    float roads3[2]={90,0};
    maneuver_state_t u=m(ICON_UTURN,-180);
    CHECK(cr_joined_prune_second(&u,&l90,roads3,2)==1 && roads3[0]==0);
    float keep[2]={90,0};
    CHECK(cr_joined_prune_second(&r90,&l90,keep,2)==2);                 // a 90 degree first: all roads stay
    maneuver_state_t rab=m(ICON_ROUNDABOUT,90);
    CHECK(cr_joined_prune_second(&hr,&rab,keep,2)==2);                  // roundabout arms always stay
    maneuver_state_t straight=m(ICON_TURN,10);
    CHECK(cr_joined_prune_second(&hr,&straight,keep,2)==2);             // no side to keep
    CHECK(cr_joined_prune_second(&hr,&l90,nullptr,2)==0);
}

int main() {
    decoding();
    font();
    geometry();
    fades();
    placement();
    joined();
    if(failures) {std::fprintf(stderr,"then_chip_test: %d failure(s)\n",failures);return 1;}
    std::printf("then_chip_test: OK\n");
    return 0;
}
