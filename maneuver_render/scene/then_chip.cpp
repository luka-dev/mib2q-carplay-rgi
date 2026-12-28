/* Following Turn chip (#232). Screen-space card, drawn in the overlay pass after
 * the lane row. Geometry is compiled once per content change, never per frame. */
#include <cmath>
#include <cstdlib>
#include <cstring>
#include "../then_chip.h"
#include "../then_font.h"
#include "../lane_panel.h"
#include "../render.h"

// QNX 6.5 xtgmath float fmin/fmax templates recurse with GCC 8.5: use ::fminf/::fmaxf.
namespace {
constexpr float Height=22, Margin=5, Padding=6, Gap=5, Radius=5, Ring=1.25f;
constexpr float Clearance=3;   // route to card, source pixels
constexpr float ArrowScale=.62f, Units=CR_THEN_FONT_UNITS;
constexpr double FadeSeconds=.25;
constexpr int MaxGlyphRects=80, TextVertices=CR_THEN_TEXT_MAX*MaxGlyphRects*6;
constexpr int IconVertices=1024, CardVertices=256, Corner=6;

struct Mesh {
    float *xy;int count,capacity;
    void vertex(float x,float y) {
        if(count>=capacity)return;
        xy[count*2]=x;xy[count*2+1]=y;++count;
    }
    void triangle(float ax,float ay,float bx,float by,float cx,float cy) {
        if(count+3>capacity)return;
        vertex(ax,ay);vertex(bx,by);vertex(cx,cy);
    }
    void rect(float x,float y,float w,float h) {
        triangle(x,y,x+w,y,x+w,y+h);triangle(x,y,x+w,y+h,x,y+h);
    }
    void quad(const float *a,const float *b,const float *c,const float *d) {
        triangle(a[0],a[1],b[0],b[1],c[0],c[1]);triangle(a[0],a[1],c[0],c[1],d[0],d[1]);
    }
    void shift(int first,float dx,float dy) {
        for(int v=first;v<count;++v) {xy[v*2]+=dx;xy[v*2+1]+=dy;}
    }
    void bounds(int first,float b[4]) const {
        b[0]=b[1]=1e9f;b[2]=b[3]=-1e9f;
        for(int v=first;v<count;++v) {
            b[0]=::fminf(b[0],xy[v*2]);b[2]=::fmaxf(b[2],xy[v*2]);
            b[1]=::fminf(b[1],xy[v*2+1]);b[3]=::fmaxf(b[3],xy[v*2+1]);
        }
    }
};

const cr_then_font_glyph_t *font_glyph(char c) {
    for(int i=0;i<CR_THEN_FONT_GLYPHS;++i)if(cr_then_font_glyphs[i].ch==c)return &cr_then_font_glyphs[i];
    return nullptr;
}
float text_width(const char *text) {
    float w=0;
    for(;*text;++text) if(const cr_then_font_glyph_t *g=font_glyph(*text)) w+=g->advance/Units;
    return w;
}
void text(Mesh &m,const char *s,float x,float y) {
    for(;*s;++s) {
        const cr_then_font_glyph_t *g=font_glyph(*s);
        if(!g)continue;
        for(int r=0;r<g->count && r<MaxGlyphRects;++r) {
            const cr_then_font_rect_t &q=cr_then_font_rects[g->first+r];
            m.rect(x+q.x/Units,y+q.y/Units,q.w/Units,q.h/Units);
        }
        x+=g->advance/Units;
    }
}

/* Mitred strip through p[0..n): no gaps at the arc joints. */
void strip(Mesh &m,const float *p,int n,float width) {
    float prev_l[2]={0,0},prev_r[2]={0,0};
    for(int i=0;i<n;++i) {
        int a=i?i-1:0,b=i+1<n?i+1:n-1;
        float d0x=p[i*2]-p[a*2],d0y=p[i*2+1]-p[a*2+1],d1x=p[b*2]-p[i*2],d1y=p[b*2+1]-p[i*2+1];
        float l0=std::sqrt(d0x*d0x+d0y*d0y),l1=std::sqrt(d1x*d1x+d1y*d1y);
        if(l0>0) {d0x/=l0;d0y/=l0;}
        if(l1>0) {d1x/=l1;d1y/=l1;}
        if(l0<=0) {d0x=d1x;d0y=d1y;}
        if(l1<=0) {d1x=d0x;d1y=d0y;}
        float nx=-(d0y+d1y),ny=d0x+d1x,nl=std::sqrt(nx*nx+ny*ny);
        if(nl<=0) {nx=-d0y;ny=d0x;nl=1;}
        nx/=nl;ny/=nl;
        float s=width*.5f/::fmaxf(.55f,nx*(-d1y)+ny*d1x);
        float left[2]={p[i*2]+nx*s,p[i*2+1]+ny*s},right[2]={p[i*2]-nx*s,p[i*2+1]-ny*s};
        if(i)m.quad(prev_l,left,right,prev_r);
        prev_l[0]=left[0];prev_l[1]=left[1];prev_r[0]=right[0];prev_r[1]=right[1];
    }
}
/* Stock-style roundabout pictogram: a grey island, entered from below and
 * circulated anticlockwise (right-hand traffic) or clockwise, leaving at the exit
 * bucket (0 straight, +2 right). A U-turn enters and leaves side by side. */
void roundabout(Mesh &m,Mesh &island,int direction,int left_hand) {
    const float r=4.6f,w=2.2f,entry=3.6f,out=1.8f,head=3.4f,half=3.1f;
    const float side=left_hand?-1.f:1.f;    // +1: anticlockwise on screen
    for(int i=0;i<16;++i) {
        float a=i*6.2831853f/16,b=(i+1)*6.2831853f/16,ri=r-w*.5f-.7f;
        island.triangle(0,0,ri*std::sin(a),-ri*std::cos(a),ri*std::sin(b),-ri*std::cos(b));
    }
    int uturn=direction==4 || direction==-4;
    float start=side*(uturn?150.f:180.f);   // degrees clockwise from straight up
    float target=uturn?-start:direction*45.f;
    if(side>0 && target>=start)target-=360;
    if(side<0 && target<=start)target+=360;
    float p[64];int n=0;
    float sa=start*.017453293f;
    p[n*2]=r*std::sin(sa);p[n*2+1]=r+entry;++n;
    int steps=1+(int)(::fabsf(target-start)/15.f);
    for(int i=0;i<=steps && n<30;++i) {
        float a=(start+(target-start)*i/steps)*.017453293f;
        p[n*2]=r*std::sin(a);p[n*2+1]=-r*std::cos(a);++n;
    }
    float a=target*.017453293f,dx=std::sin(a),dy=-std::cos(a);
    if(uturn) {dx=0;dy=1;}                   // straight back down beside the entry
    float ex=p[(n-1)*2]+dx*out,ey=p[(n-1)*2+1]+dy*out;
    p[n*2]=ex;p[n*2+1]=ey;++n;
    strip(m,p,n,w);
    m.triangle(ex+dx*head,ey+dy*head,ex-dy*half,ey+dx*half,ex+dy*half,ey-dx*half);
}
void flag(Mesh &m) {
    m.rect(0,0,1.8f,15);
    for(int row=0;row<3;++row)for(int col=0;col<4;++col)
        if((row+col)%2==0)m.rect(1.8f+col*2.3f,row*2.3f,2.3f,2.3f);
}
void arrow(Mesh &m,int direction) {
    int first=m.count;
    m.count+=cr_lane_glyph_triangles(m.xy+first*2,m.capacity-first,direction);
    for(int v=first;v<m.count;++v) {m.xy[v*2]*=ArrowScale;m.xy[v*2+1]*=ArrowScale;}
}

/* Rounded rectangle contour, clockwise from the top-left arc. */
int contour(float *p,float w,float h,float inset) {
    const float r=Radius-inset;int n=0;
    const float cx[4]={w-Radius,w-Radius,Radius,Radius},cy[4]={Radius,h-Radius,h-Radius,Radius};
    for(int c=0;c<4;++c)for(int i=0;i<=Corner;++i) {
        float a=(c*90.f+i*90.f/Corner-90.f)*.017453293f;   // starts at the top of the right edge
        p[n*2]=cx[c]+r*std::cos(a);p[n*2+1]=cy[c]+r*std::sin(a);++n;
    }
    return n;
}
void card(Mesh &fill,Mesh &edge,float w,float h) {
    float outer[4*(Corner+1)*2],inner[4*(Corner+1)*2];
    int n=contour(outer,w,h,0);contour(inner,w,h,Ring);
    for(int i=0;i<n;++i) {
        int j=(i+1)%n;
        fill.triangle(w*.5f,h*.5f,inner[i*2],inner[i*2+1],inner[j*2],inner[j*2+1]);
        edge.quad(outer+i*2,outer+j*2,inner+j*2,inner+i*2);
    }
}
float easing(float t) {return t*t*(3-2*t);}
}

struct cr_then_chip {
    cr_then_t shown;
    int placed;                  // corner from cr_then_chip_place; -1 hidden, -2 Java's
    int compact;                 // placed without its text: the icon-only square
    float from,target,w,h,cw,compact_dx;
    double changed;
    Mesh fill,edge,icon,dim,label,cfill,cedge;
    float fill_xy[CardVertices*2],edge_xy[CardVertices*2],icon_xy[IconVertices*2],dim_xy[CardVertices*2];
    float cfill_xy[CardVertices*2],cedge_xy[CardVertices*2];
    float label_xy[TextVertices*2];
};

namespace {
float alpha(const cr_then_chip *c,double now) {
    float t=(float)((now-c->changed)/FadeSeconds);
    t=easing(::fmaxf(0.f,::fminf(1.f,t)));
    return c->from+(c->target-c->from)*t;
}
void compile(cr_then_chip *c) {
    c->fill.count=c->edge.count=c->icon.count=c->dim.count=c->label.count=0;
    c->cfill.count=c->cedge.count=0;
    const cr_then_t &t=c->shown;
    if(t.kind==CR_THEN_ROUNDABOUT)roundabout(c->icon,c->dim,t.direction,t.left_hand);
    else if(t.kind==CR_THEN_ARRIVAL)flag(c->icon);
    else arrow(c->icon,t.direction);
    float b[4],d[4];c->icon.bounds(0,b);c->dim.bounds(0,d);
    if(c->dim.count) {b[0]=::fminf(b[0],d[0]);b[1]=::fminf(b[1],d[1]);b[2]=::fmaxf(b[2],d[2]);b[3]=::fmaxf(b[3],d[3]);}
    float iw=c->icon.count?b[2]-b[0]:0,tw=text_width(t.text);
    c->h=Height;c->w=::fmaxf(Height,Padding*2+iw+(tw>0?Gap+tw:0));   // icon-only: square
    float ix=tw>0?Padding:(c->w-iw)*.5f;
    c->icon.shift(0,ix-b[0],Height*.5f-(b[1]+b[3])*.5f);
    c->dim.shift(0,ix-b[0],Height*.5f-(b[1]+b[3])*.5f);
    float band=(CR_THEN_FONT_DIGIT_TOP+CR_THEN_FONT_DIGIT_BOTTOM)*.5f/Units;
    text(c->label,t.text,Padding+iw+Gap,Height*.5f-band);
    card(c->fill,c->edge,c->w,c->h);
    /* Compact fallback: the same icon centred in the icon-only card. */
    c->cw=::fmaxf(Height,Padding*2+iw);
    c->compact_dx=(c->cw-iw)*.5f-ix;
    card(c->cfill,c->cedge,c->cw,c->h);
}
}

extern "C" {
cr_then_chip_t *cr_then_chip_create(void) {
    cr_then_chip_t *c=static_cast<cr_then_chip_t *>(std::calloc(1,sizeof(cr_then_chip_t)));
    if(!c)return nullptr;
    c->fill={c->fill_xy,0,CardVertices};c->edge={c->edge_xy,0,CardVertices};
    c->icon={c->icon_xy,0,IconVertices};c->dim={c->dim_xy,0,CardVertices};
    c->label={c->label_xy,0,TextVertices};
    c->cfill={c->cfill_xy,0,CardVertices};c->cedge={c->cedge_xy,0,CardVertices};
    c->placed=-2;
    return c;
}
void cr_then_chip_destroy(cr_then_chip_t *c) {std::free(c);}
void cr_then_chip_clear(cr_then_chip_t *c) {
    if(!c)return;
    std::memset(&c->shown,0,sizeof(c->shown));
    c->from=c->target=0;c->changed=0;
}
int cr_then_chip_update(cr_then_chip_t *c,const cr_then_t *t,double now) {
    if(!c)return 0;
    int show=t && t->state!=CR_THEN_HIDDEN;
    if(!show) {
        if(c->target<=0)return 0;
        c->from=alpha(c,now);c->target=0;c->changed=now;   // fade out the last content
        return 1;
    }
    int changed=std::memcmp(t,&c->shown,sizeof(*t))!=0;
    if(changed) {c->shown=*t;compile(c);}   // content swaps instantly
    if(c->target<1) {c->from=alpha(c,now);c->target=1;c->changed=now;changed=1;}
    return changed;
}
int cr_then_chip_animating(const cr_then_chip_t *c,double now) {
    return c && c->from!=c->target && now<c->changed+FadeSeconds;
}
void cr_then_chip_size(const cr_then_t *t,float *w,float *h) {
    static cr_then_chip_t *scratch;
    if(!scratch)scratch=cr_then_chip_create();
    if(w)*w=0;
    if(h)*h=0;
    if(!scratch || !t || t->state==CR_THEN_HIDDEN)return;
    scratch->shown=*t;compile(scratch);
    if(w)*w=scratch->w;
    if(h)*h=scratch->h;
}
namespace {
float corner_x(const cr_then_chip *c,cr_rect_t visible,int corner,int compact) {
    float w=compact?c->cw:c->w;
    return corner==CR_THEN_LEFT?visible.x+Margin:visible.x+visible.w-Margin-w;
}
}
int cr_then_chip_place(cr_then_chip_t *c,cr_rect_t visible,cr_then_blocked_fn blocked,void *ctx) {
    if(!c)return -1;
    c->placed=-2;c->compact=0;
    if(c->shown.state==CR_THEN_HIDDEN || visible.w<c->w+Margin*2 || visible.h<c->h+Margin*2)return -1;
    if(!blocked)return c->shown.corner;
    /* Full card in Java's corner, then the other; then the icon alone in each. */
    const int order[2]={c->shown.corner,c->shown.corner==CR_THEN_LEFT?CR_THEN_RIGHT:CR_THEN_LEFT};
    const int sizes=c->label.count?2:1;
    for(int compact=0;compact<sizes;++compact)
        for(int i=0;i<2;++i) {
            float w=compact?c->cw:c->w,x=corner_x(c,visible,order[i],compact),y=visible.y+Margin;
            const float r[4]={x-Clearance,y-Clearance,x+w+Clearance,y+c->h+Clearance};
            if(!blocked(ctx,r)) {c->placed=order[i];c->compact=compact;return order[i]+2*compact;}
        }
    c->placed=-1;
    return -1;
}
void cr_then_chip_draw(const cr_then_chip_t *c,cr_rect_t visible,double now) {
    if(!c || c->shown.state==CR_THEN_HIDDEN || c->placed==-1)return;
    float a=alpha(c,now);
    if(a<=0 || visible.w<c->w+Margin*2 || visible.h<c->h+Margin*2)return;
    const int compact=c->placed>=0 && c->compact;
    float x=corner_x(c,visible,c->placed>=0?c->placed:c->shown.corner,compact);
    float y=visible.y+Margin;
    int close=c->shown.state==CR_THEN_CLOSE;
    const Mesh &fill=compact?c->cfill:c->fill,&edge=compact?c->cedge:c->edge;
    const float ix=x+(compact?c->compact_dx:0);
    render_begin_overlay(visible);
    render_overlay_mesh(fill.xy,fill.count,x,y,.06f,.07f,.08f,.88f*a);
    if(close)render_overlay_mesh(edge.xy,edge.count,x,y,0,.75f,.95f,a);
    else render_overlay_mesh(edge.xy,edge.count,x,y,.45f,.45f,.45f,.90f*a);
    render_overlay_mesh(c->dim.xy,c->dim.count,ix,y,.50f,.50f,.50f,a);
    if(close)render_overlay_mesh(c->icon.xy,c->icon.count,ix,y,0,.75f,.95f,a);
    else render_overlay_mesh(c->icon.xy,c->icon.count,ix,y,.85f,.85f,.85f,a);
    float g=close?.97f:.85f;
    if(!compact)render_overlay_mesh(c->label.xy,c->label.count,x,y,g,g,g,a);
    render_end_overlay();
}
}
