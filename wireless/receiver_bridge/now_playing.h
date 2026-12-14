/* Bounded iAP2 metadata decode shared by host sanitizers and QNX adapter. */
#ifndef MHI2Q_NOW_PLAYING_H
#define MHI2Q_NOW_PLAYING_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#define NP_FRAME_MAX 4096u
#define NP_TEXT_MAX 255u
enum { NP_TITLE,NP_DURATION,NP_ALBUM,NP_ARTIST,NP_GENRE,NP_COMPOSER,
       NP_STATUS,NP_ELAPSED,NP_SHUFFLE,NP_REPEAT,NP_APP,NP_FIELDS };
struct np_update {
    uint32_t mask,number[NP_FIELDS];
    char text[NP_FIELDS][NP_TEXT_MAX+1];
};
static inline unsigned np_be16(const uint8_t *p){return ((unsigned)p[0]<<8)|p[1];}
static inline int np_text(char *out,const uint8_t *p,size_t n) {
    if(n && p[n-1]==0)--n;
    if(n>NP_TEXT_MAX)return -1;
    for(size_t i=0;i<n;) {
        uint32_t c=p[i++];unsigned k;uint32_t min;
        if(c<0x80){if(c<32||c==127)return -1;continue;}
        if(c>=0xc2&&c<=0xdf){k=1;min=0x80;c&=31;}
        else if(c>=0xe0&&c<=0xef){k=2;min=0x800;c&=15;}
        else if(c>=0xf0&&c<=0xf4){k=3;min=0x10000;c&=7;}
        else return -1;
        if(k>n-i)return -1;
        while(k--){if((p[i]&0xc0)!=0x80)return -1;c=(c<<6)|(p[i++]&63);}
        if(c<min||c>0x10ffff||(c>=0xd800&&c<=0xdfff))return -1;
    }
    memcpy(out,p,n);out[n]=0;return 0;
}
static inline int np_decode(const uint8_t *frame,size_t length,struct np_update *out) {
    struct np_update next;unsigned groups=0;memset(&next,0,sizeof(next));
    if(!frame||!out||length<6||length>NP_FRAME_MAX||memcmp(frame,"@@",2)||
       np_be16(frame+2)!=length||np_be16(frame+4)!=0x5001)return -1;
    for(size_t pos=6;pos<length;) {
        if(length-pos<4)return -1;
        size_t n=np_be16(frame+pos);unsigned group=np_be16(frame+pos+2);
        if(n<4||n>length-pos)return -1;
        if(group<=1) {
            if(groups&(1u<<group))return -1;
            groups|=1u<<group;
            for(size_t at=pos+4;at<pos+n;) {
                if(pos+n-at<4)return -1;
                size_t size=np_be16(frame+at);unsigned id=np_be16(frame+at+2);
                if(size<4||size>pos+n-at)return -1;
                int field=-1,is_text=0;unsigned width=0;
                if(group==0)switch(id) {
                    case 1:field=NP_TITLE;is_text=1;break;
                    case 4:field=NP_DURATION;width=4;break;
                    case 6:field=NP_ALBUM;is_text=1;break;
                    case 12:field=NP_ARTIST;is_text=1;break;
                    case 16:field=NP_GENRE;is_text=1;break;
                    case 18:field=NP_COMPOSER;is_text=1;break;
                }
                else switch(id) {
                    case 0:field=NP_STATUS;width=1;break;
                    case 1:field=NP_ELAPSED;width=4;break;
                    case 2:field=NP_SHUFFLE;width=1;break;
                    case 3:field=NP_REPEAT;width=1;break;
                    case 7:field=NP_APP;is_text=1;break;
                }
                if(field>=0) {
                    if(next.mask&(1u<<field))return -1;
                    next.mask|=1u<<field;
                    if(is_text){if(np_text(next.text[field],frame+at+4,size-4))return -1;}
                    else {
                        if(size!=4+width)return -1;
                        for(unsigned i=0;i<width;++i)next.number[field]=(next.number[field]<<8)|frame[at+4+i];
                        if((field==NP_STATUS&&next.number[field]>4)||
                           ((field==NP_SHUFFLE||field==NP_REPEAT)&&next.number[field]>2))return -1;
                    }
                }
                at+=size;
            }
        }
        pos+=n;
    }
    *out=next;return 0;
}
static inline int np_text_lenient(char *out,const uint8_t *p,size_t n) {
    while(n && p[n-1]==0)--n;
    size_t w=0;
    for(size_t i=0;i<n;) {
        uint8_t b=p[i];
        if(b<0x80) {
            if(w+1>NP_TEXT_MAX)break;
            out[w++]=(b<32||b==127)?' ':(char)b;
            ++i;
            continue;
        }
        unsigned k=0;uint32_t c=b,min=0;
        if(b>=0xc2&&b<=0xdf){k=1;min=0x80;c&=31;}
        else if(b>=0xe0&&b<=0xef){k=2;min=0x800;c&=15;}
        else if(b>=0xf0&&b<=0xf4){k=3;min=0x10000;c&=7;}
        else {++i;continue;}
        if(1+k>n-i)break;
        int ok=1;
        for(unsigned j=1;j<=k;++j) {
            if((p[i+j]&0xc0)!=0x80){ok=0;break;}
            c=(c<<6)|(p[i+j]&63);
        }
        if(!ok||c<min||c>0x10ffff||(c>=0xd800&&c<=0xdfff)){++i;continue;}
        if(w+1+k>NP_TEXT_MAX)break;
        memcpy(out+w,p+i,1+k);w+=1+k;i+=1+k;
    }
    out[w]=0;return 0;
}
static inline int np_decode_live(const uint8_t *frame,size_t length,struct np_update *out) {
    struct np_update next;memset(&next,0,sizeof(next));
    if(!frame||!out||length<6||length>NP_FRAME_MAX||memcmp(frame,"@@",2)||
       np_be16(frame+2)!=length||np_be16(frame+4)!=0x5001)return -1;
    for(size_t pos=6;pos<length;) {
        if(length-pos<4)return -1;
        size_t n=np_be16(frame+pos);unsigned group=np_be16(frame+pos+2);
        if(n<4||n>length-pos)return -1;
        if(group<=1) {
            for(size_t at=pos+4;at<pos+n;) {
                if(pos+n-at<4)return -1;
                size_t size=np_be16(frame+at);unsigned id=np_be16(frame+at+2);
                if(size<4||size>pos+n-at)return -1;
                int field=-1,is_text=0;unsigned width=0;
                if(group==0)switch(id) {
                    case 1:field=NP_TITLE;is_text=1;break;
                    case 4:field=NP_DURATION;width=4;break;
                    case 6:field=NP_ALBUM;is_text=1;break;
                    case 12:field=NP_ARTIST;is_text=1;break;
                    case 16:field=NP_GENRE;is_text=1;break;
                    case 18:field=NP_COMPOSER;is_text=1;break;
                }
                else switch(id) {
                    case 0:field=NP_STATUS;width=1;break;
                    case 1:field=NP_ELAPSED;width=4;break;
                    case 2:field=NP_SHUFFLE;width=1;break;
                    case 3:field=NP_REPEAT;width=1;break;
                    case 7:field=NP_APP;is_text=1;break;
                }
                if(field>=0) {
                    if(is_text) {
                        np_text_lenient(next.text[field],frame+at+4,size-4);
                        next.mask|=1u<<field;
                    } else if(size==4+width) {
                        uint32_t v=0;
                        for(unsigned i=0;i<width;++i)v=(v<<8)|frame[at+4+i];
                        if((field==NP_STATUS&&v>4)||
                           ((field==NP_SHUFFLE||field==NP_REPEAT)&&v>2)) {
                            /* Ignore unrecognized future enum values without dropping the frame. */
                        } else {
                            next.number[field]=v;
                            next.mask|=1u<<field;
                        }
                    }
                }
                at+=size;
            }
        }
        pos+=n;
    }
    *out=next;return 0;
}
/* Extract Group 0 PersistentIdentifier (TLV 0) and ArtworkFileTransferIdentifier
 * presence (TLV 26) so track-transition merging matches coverart_hook.c. */
static inline void np_frame_meta(const uint8_t *frame,size_t length,
                                 int *has_item,uint64_t *item,int *has_file) {
    *has_item=0;*item=0;*has_file=0;
    if(!frame||length<6||length>NP_FRAME_MAX||memcmp(frame,"@@",2)||
       np_be16(frame+2)!=length||np_be16(frame+4)!=0x5001)return;
    for(size_t pos=6;pos+4<=length;) {
        size_t n=np_be16(frame+pos);unsigned group=np_be16(frame+pos+2);
        if(n<4||n>length-pos)return;
        if(group==0) {
            for(size_t at=pos+4;at+4<=pos+n;) {
                size_t size=np_be16(frame+at);unsigned id=np_be16(frame+at+2);
                if(size<4||size>pos+n-at)return;
                if(id==0&&size==12) {
                    uint64_t v=0;
                    for(unsigned i=0;i<8;++i)v=(v<<8)|frame[at+4+i];
                    *has_item=1;*item=v;
                } else if(id==26) {
                    *has_file=1;
                }
                at+=size;
            }
        }
        pos+=n;
    }
}
/* Merge a partial 0x5001 update into the retained Now Playing state.
 * Clears stale track fields (artist/album/duration/genre/composer) on a genuine
 * new track title, while preserving them across mid-track live lyric updates
 * (title-only / same-artist deltas without TLV 26) and same-PersistentID updates,
 * matching stock wired dio_manager and coverart_hook.c. */
static inline void np_merge_update(struct np_update *next,
                                   const struct np_update *retained,
                                   const struct np_update *update,
                                   uint64_t *next_item,
                                   uint64_t retained_item,
                                   int has_item,uint64_t item,int has_file) {
    const unsigned track_mask=(1u<<NP_STATUS)-1;
    *next=*retained;
    *next_item=retained_item;
    int same_id=has_item&&item!=0&&item==retained_item;
    int item_changed=!same_id&&has_item&&retained_item!=0&&item!=retained_item;
    int has_title=(update->mask&(1u<<NP_TITLE))!=0;
    int had_title=(retained->mask&(1u<<NP_TITLE))!=0&&retained->text[NP_TITLE][0]!=0;
    int title_changed=has_title&&(!had_title||strcmp(update->text[NP_TITLE],retained->text[NP_TITLE])!=0);
    const char *ret_artist=(retained->mask&(1u<<NP_ARTIST))?retained->text[NP_ARTIST]:"";
    const char *ret_album=(retained->mask&(1u<<NP_ALBUM))?retained->text[NP_ALBUM]:"";
    int had_duration=(retained->mask&(1u<<NP_DURATION))!=0&&retained->number[NP_DURATION]!=0;
    int has_track_anchor=ret_artist[0]!=0||ret_album[0]!=0||had_duration;
    int artist_differs=(update->mask&(1u<<NP_ARTIST))&&strcmp(update->text[NP_ARTIST],ret_artist)!=0;
    int album_differs=(update->mask&(1u<<NP_ALBUM))&&strcmp(update->text[NP_ALBUM],ret_album)!=0;
    int duration_differs=(update->mask&(1u<<NP_DURATION))&&had_duration&&
                         update->number[NP_DURATION]!=retained->number[NP_DURATION];
    int is_lyric_update=!same_id&&!item_changed&&had_title&&title_changed&&
                        update->text[NP_TITLE][0]!=0&&!has_file&&has_track_anchor&&
                        !artist_differs&&!album_differs&&!duration_differs;
    int empty_title=has_title&&update->text[NP_TITLE][0]==0;
    if(empty_title||(title_changed&&!same_id&&!is_lyric_update)) {
        next->mask&=~track_mask;
        for(unsigned i=0;i<NP_STATUS;++i){next->number[i]=0;next->text[i][0]=0;}
        *next_item=0;
    } else if(item_changed) {
        *next_item=0;
    }
    if(has_item)*next_item=item;
    for(unsigned i=0;i<NP_FIELDS;++i)if(update->mask&(1u<<i)) {
        next->mask|=1u<<i;next->number[i]=update->number[i];
        memcpy(next->text[i],update->text[i],sizeof(next->text[i]));
    }
}
int now_playing_capture(void *manager);
int now_playing_submit(const uint8_t *frame,size_t length);
#endif
