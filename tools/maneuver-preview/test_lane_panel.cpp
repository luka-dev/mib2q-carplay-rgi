#include <cmath>
#include <cstdlib>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "lane_panel.h"
#include "lane_fixtures.h"
#include "fixtures.h"
#include "render.h"
#include "then_chip.h"
struct RouteHit {cr_scene_t *scene;float m[16];};
static int route_hit(void *ctx,const float r[4]) {
    RouteHit *h=static_cast<RouteHit *>(ctx);
    return cr_scene_route_overlaps(h->scene,h->m,0,0,r);
}

#ifdef PLATFORM_QNX
#include <signal.h>
#include <unistd.h>
static void timeout(int) {
    const char message[]="Lane panel QNX CPU test TIMEOUT\n";
    (void)write(2,message,sizeof(message)-1);
    _exit(90);
}
#endif
int main() {
#ifdef PLATFORM_QNX
    // Catch target-only math-template recursion without leaving a spinning probe.
    signal(SIGALRM,timeout);alarm(10);
    setvbuf(stdout,nullptr,_IONBF,0);
#endif
    cr_lane_panel_layout_t small,wide;
    cr_lane_guidance_t g=sample_lanes(0),original=g;
    cr_lane_panel_layout(&small,&g,210);cr_lane_panel_layout(&wide,&g,328);
    assert(small.capacity==5 && small.count==5 && small.cells[0].overflow==-1);
    assert(wide.capacity==8 && wide.count==8);
    assert(small.width<=210-8 && wide.width<=328-8);
    assert(!std::memcmp(&g,&original,sizeof(g)));
    for(int count=1;count<=8;++count)for(int best=0;best<count;++best) {
        g=sample_lanes(0);g.count=count;
        for(int i=0;i<count;++i)g.lanes[i].status=i==best?2:0;
        cr_lane_panel_layout(&small,&g,210);cr_lane_panel_layout(&wide,&g,328);
        int found=0,overflow=0;
        for(int i=0;i<small.count;++i) {
            if(small.cells[i].overflow)++overflow;
            else if(small.cells[i].source==best)++found;
        }
        assert(found==1 && overflow==(count>5));
        assert(wide.count==count);
        for(int i=0;i<count;++i)assert(wide.cells[i].source==i && !wide.cells[i].overflow);
    }
    g=sample_lanes(0);g.lanes[0].status=2;
    cr_lane_panel_layout(&small,&g,210);assert(small.cells[0].overflow==-1); // equal best edges: right
    g.lanes[7].status=0;g.lanes[0].status=1;
    cr_lane_panel_layout(&small,&g,210);assert(small.cells[0].overflow==-1); // recommended is not best
    for(int i=0;i<8;++i)g.lanes[i].position=7-i;
    cr_lane_panel_layout(&wide,&g,328);assert(wide.cells[0].source==7 && wide.cells[7].source==0);
    g.lanes[0].position=65535;
    cr_lane_panel_layout(&wide,&g,328);assert(wide.cells[0].source==0); // incomplete order: no guessing
    for(int status : {0,1,2,255}) {
        g=sample_lanes(4);g.lanes[2].status=status;
        cr_lane_panel_layout(&small,&g,210);
        assert(small.cells[2].count==2 && small.cells[2].recommended==(status==2));
    }
    for(int sentinel : {1000,-1000,181,-181,32767,-32768}) {
        g=sample_lanes(5);g.lanes[0].primary=sentinel;
        for(int i=0;i<3;++i)g.lanes[0].angles[i]=sentinel;
        cr_lane_panel_layout(&small,&g,210);
        assert(!small.cells[0].count && !small.cells[0].recommended);
        g.lanes[0].angles[0]=45;
        cr_lane_panel_layout(&small,&g,210);
        assert(small.cells[0].count==1 && !small.cells[0].recommended);
    }
    g=sample_lanes(0);
    for(int i=0;i<g.count;++i) {
        g.lanes[i].primary=i%2?1000:-1000;g.lanes[i].angle_count=0;
    }
    cr_lane_panel_layout(&small,&g,210);assert(!small.count);
    cr_lane_panel_layout(&wide,&g,328);assert(!wide.count);
    g.lanes[0].primary=45;g.lanes[0].status=2;
    cr_lane_panel_layout(&small,&g,210);
    assert(small.cells[4].overflow==1); // Unknown status=2 at right cannot win.
    cr_lane_panel_t *panel=cr_lane_panel_create();assert(panel);
    // Compile all combinations, including the densest three-branch U-turn mesh.
    for(int a=-180;a<=180;a+=45)for(int b=-180;b<=180;b+=45)for(int c=-180;c<=180;c+=45) {
        g=sample_lanes(0);
        for(int i=0;i<8;++i) {
            g.lanes[i].primary=a;g.lanes[i].angles[0]=b;g.lanes[i].angles[1]=c;
            g.lanes[i].angle_count=2;g.lanes[i].status=2;
        }
        cr_lane_panel_update(panel,&g,328,10);
        assert(!cr_lane_panel_update(panel,&g,328,10.01));
        assert(cr_lane_panel_animating(panel,10.01) && !cr_lane_panel_animating(panel,11));
    }
    g.showing=0;assert(cr_lane_panel_update(panel,&g,210,12));
    assert(!cr_lane_panel_animating(panel,12));
    cr_lane_panel_layout(&small,&g,210);assert(!small.count);
    g.showing=1;g.count=255;cr_lane_panel_layout(&small,&g,210);assert(!small.count);
    cr_lane_panel_layout(&small,&original,NAN);assert(!small.count);
    cr_lane_panel_layout(&small,&original,40);assert(!small.count);
    cr_lane_panel_clear(panel);cr_lane_panel_destroy(panel);
    extern float g_3d_offset_adjust;g_3d_offset_adjust=-.16f;
    cr_scene_t *scene=cr_scene_create();assert(scene);
    panel=cr_lane_panel_create();g=sample_lanes(0);
    cr_scene_view_t view={};view.compact=1;render_build_layout_matrix(view.projection,328.f/181);
    for(int c=0;c<CASES;++c) {
        cr_scene_input_t input={};input.maneuver=sample_maneuver(c);input.generation=c+1;
        assert(cr_scene_prepare(scene,&input,&view));
        cr_lane_panel_update(panel,&g,210,20);
        float frame[3],wide_frame[3],m[16],b[4],head[4];
        cr_lane_panel_framing(panel,scene,nullptr,frame);
        assert(frame[2]>=.12f && frame[2]<=.18001f);
        cr_lane_panel_update(panel,&g,328,20);
        cr_lane_panel_framing(panel,scene,nullptr,wide_frame);
        assert(!std::memcmp(frame,wide_frame,sizeof(frame))); // always use SMALL safety frame
        render_build_framing_matrix(m,328.f/181,frame[2]);
        if(cr_scene_project_bounds(scene,m,b,head)) {
            for(int axis=0;axis<2;++axis) {b[axis]+=frame[axis];b[axis+2]+=frame[axis];head[axis]+=frame[axis];head[axis+2]+=frame[axis];}
            bool fits=b[0]>=62.99f && b[1]>=30.99f && b[2]<=265.01f && b[3]<=133.01f;
            if(!fits)std::fprintf(stderr,"Panel frame FAIL %d %s bounds %.2f %.2f %.2f %.2f dolly %.2f\n",c,fixtures[c].name,b[0],b[1],b[2],b[3],frame[2]);
            assert(fits);
            assert(head[3]<=133.01f);
        }
    }
    g.showing=0;cr_lane_panel_update(panel,&g,210,30);
    float off[3];cr_lane_panel_framing(panel,scene,nullptr,off);assert(off[0]==0 && off[1]==0 && off[2]==0);
    cr_scene_destroy(scene);cr_lane_panel_destroy(panel);
    std::puts("Panel camera: always dollies with lanes; 32 maneuvers fit the SMALL safe frame above the fade in both stages; hide restores ordinary pose PASS");
    {
        /* Following Turn card placement against the real projected route (#232). */
        cr_scene_t *scene=cr_scene_create();assert(scene);
        cr_scene_view_t view={};view.compact=1;render_build_layout_matrix(view.projection,328.f/181);
        cr_then_chip_t *chip=cr_then_chip_create();assert(chip);
        const cr_rect_t popup={CR_POPUP_X,CR_POPUP_Y,CR_POPUP_W,CR_POPUP_H};
        const float screen[4]={-1000,-1000,2000,2000},away[4]={-500,-500,-400,-400};
        int outcome[4][2]={{0}},cases=0;   // [full Java, full other, icon only, hidden][Java corner]
        for(int c=0;c<CASES;++c) {
            cr_scene_input_t input={};input.maneuver=sample_maneuver(c);input.generation=500+c;
            assert(cr_scene_prepare(scene,&input,&view));
            RouteHit h={scene,{0}};render_build_view_matrix(h.m,328.f/181,0);
            float box[4],head[4];
            if(!cr_scene_project_bounds(scene,h.m,box,head))continue;
            ++cases;
            assert(cr_scene_route_overlaps(scene,h.m,0,0,screen)==1);
            assert(cr_scene_route_overlaps(scene,h.m,0,0,away)==0);
            /* Shifting by (dx, dy) is the same as moving the rect the other way. */
            const float probe[4]={box[0],box[1],box[0]+20,box[1]+20},moved[4]={box[0]+7,box[1]-5,box[0]+27,box[1]+15};
            assert(cr_scene_route_overlaps(scene,h.m,7,-5,moved)==cr_scene_route_overlaps(scene,h.m,0,0,probe));
            for(int java=0;java<2;++java) {
                uint8_t pkt[46]={0};const char *text="0.3 mi";
                pkt[0]=CR_THEN_CLOSE;pkt[1]=(uint8_t)(java?2:-2);pkt[2]=CR_THEN_ARROW;pkt[3]=(uint8_t)java;
                pkt[4]=(uint8_t)std::strlen(text);std::memcpy(pkt+5,text,std::strlen(text));
                cr_then_t t;assert(cr_then_decode(pkt,&t));
                cr_then_chip_update(chip,&t,c);
                int placed=cr_then_chip_place(chip,popup,route_hit,&h);
                int k=placed<0?3:placed>=2?2:(placed&1)==java?0:1;
                ++outcome[k][java];
                /* Whatever was chosen is clear of the route, padded. */
                if(placed>=0) {
                    float w,hh;cr_then_chip_size(&t,&w,&hh);
                    if(placed>=2)w=hh;   // icon-only arrow card is square
                    int corner=placed&1;
                    float x=corner==CR_THEN_LEFT?popup.x+5:popup.x+popup.w-5-w;
                    const float r[4]={x-3,popup.y+5-3,x+w+3,popup.y+5+hh+3};
                    assert(!cr_scene_route_overlaps(scene,h.m,0,0,r));
                }
            }
        }
        std::printf("Following Turn placement, %d maneuvers x 2 corners in the small crop: "
                    "full card in Java's corner %d, other corner %d, icon only %d, hidden %d PASS\n",
                    cases,outcome[0][0]+outcome[0][1],outcome[1][0]+outcome[1][1],
                    outcome[2][0]+outcome[2][1],outcome[3][0]+outcome[3][1]);
        cr_then_chip_destroy(chip);cr_scene_destroy(scene);
    }
    std::puts("Lane panel: 5/8 capacity, overflow retains best, right tie, order, unknowns, branch colours, 729 geometry combinations and reset PASS");
}
