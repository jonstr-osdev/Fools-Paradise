#include "proc/document.h"
#include "task/task.h"
#include "stdlib/stdio.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "video/console.h"
#include "video/font_scale.h"
#include "fs/fpfs.h"
#include "dbg.h"
#include "mm/pmm.h"
#include "drivers/hda.h"

/* Slots never migrate or alias a different name. MOSL borrows the payload
 * until replacement. Only the kernel owns these copies, including after exit. */
#define SLOTS 64
#define BOOKS 8
#define EVENTS 128
#define DOC_HEAP_MAX (8u * 1024u * 1024u)
typedef struct {
    u32 book, owner;
    doc_value_t v;
    union {
        para_sprite_t  sprite;
        para_mesh3d_t  mesh;
        doc_wave_t     wave;
        doc_sea_mesh_t sea_mesh;
        doc_sound_t    sound;
        doc_tex_t      tex;
    };
    void *heap_buf;
    u32   heap_bytes;
    u32 image[DOC_W * DOC_H];
} entry_t;
static entry_t entries[SLOTS];
static char books[BOOKS][48];

static bool identifier(const char *s)
{
    if (!s || !*s) return false;
    for (u32 i=0; s[i]; ++i)
        if (i>=47 || !(s[i]=='_' || (s[i]>='a' && s[i]<='z') || (s[i]>='A' && s[i]<='Z') ||
                       (i && s[i]>='0' && s[i]<='9'))) return false;
    return true;
}

static u32 current_book(void) { return task_current()->doc_book; }

u32 doc_use(const char *book)
{
    if (!identifier(book)) return 0;
    for (u32 i=0; i<BOOKS; ++i)
    {
        if (!books[i][0]) strcpy(books[i], book);
        if (!strcmp(books[i],book)) return task_current()->doc_book = i+1;
    }
    return 0;
}

u32 doc_id(const char *name)
{
    if (!name || !*name) return 0;
    for (u32 i=0; i<SLOTS; ++i)
        if (entries[i].book==current_book() && !strcmp(entries[i].v.name,name)) return i+1;
    return 0;
}

u32 doc_kind(const char *name)
{
    u32 id=doc_id(name);
    return id ? entries[id-1].v.kind : 0;
}

void *doc_get(const char *name, u32 kind)
{
    u32 id=doc_id(name);
    if (!id || entries[id-1].v.kind!=kind) return 0;
    entry_t *e=&entries[id-1];
    if (kind==DOC_SEA_MESH) return (void *)&e->sea_mesh;
    if (kind==DOC_SOUND)    return (void *)&e->sound;
    if (kind==DOC_TEX)      return (void *)&e->tex;
    return kind>=DOC_TEXT ? (void *)e->v.text : (void *)&e->sprite;
}

static bool valid(doc_value_t *v)
{
    if (!identifier(v->name)) return false;
    if (v->kind==DOC_LINK) return identifier(v->text);
    if (v->kind==DOC_TEXT) return true;
    if (!v->a || !v->b) return false;
    if (v->kind==DOC_WAVE) return v->a<=DOC_BYTES/2 && v->b>=4000 && v->b<=192000;
    if (v->a>64 || v->b>64) return false;
    if (v->kind==DOC_SPRITE) return true;
    if (v->kind!=DOC_MESH) return false;
    for (u32 i=0; i<v->b; ++i)
        if (v->tris[i].i0>=v->a || v->tris[i].i1>=v->a || v->tris[i].i2>=v->a) return false;
    return true;
}

static u32 publish(doc_value_t *v)
{
    if (!valid(v)) return 0;
    u32 id=doc_id(v->name);
    if (id && entries[id-1].v.kind!=v->kind) return 0;
    for (u32 i=0; !id && i<SLOTS; ++i) if (!entries[i].v.kind) id=i+1;
    if (!id) return 0;
    entry_t *e=&entries[id-1];
    e->book=current_book();
    e->owner=task_current()->id;
    e->v=*v;
    if (v->kind==DOC_SPRITE) e->sprite=(para_sprite_t){v->a,v->b,v->flags,e->v.pixels};
    if (v->kind==DOC_MESH) e->mesh=(para_mesh3d_t){v->a,v->b,v->flags,e->v.verts,e->v.tris};
    if (v->kind==DOC_WAVE) e->wave=(doc_wave_t){v->a,v->b,e->v.samples};
    dbg_printf("DOC:PUT %s id=%u kind=%u owner=%u\r\n",v->name,id,v->kind,e->owner);
    return id;
}

static u32 _publish_heap(const char *name, u32 kind, u32 a, u32 b,
                         const void *src_bytes, u32 byte_len,
                         const doc_sea_mesh_t *sm, const doc_sound_t *snd, const doc_tex_t *tx)
{
    if (!identifier(name) || !src_bytes || byte_len == 0 || byte_len > DOC_HEAP_MAX) return 0;
    u32 id = doc_id(name);
    if (id && entries[id-1].v.kind != kind) return 0;
    for (u32 i = 0; !id && i < SLOTS; ++i) if (!entries[i].v.kind) id = i + 1;
    if (!id) return 0;

    void *copy = pmm_alloc_pages((byte_len + 4095u) / 4096u);
    if (!copy) return 0;
    memcpy(copy, src_bytes, byte_len);

    entry_t *e = &entries[id-1];
    if (e->heap_buf && e->heap_bytes)
    {
        pmm_free_bulk(e->heap_buf, (e->heap_bytes + 4095u) / 4096u);
    }
    memset(&e->v, 0, sizeof(e->v));
    strcpy(e->v.name, name);
    e->v.kind = kind;
    e->v.a = a;
    e->v.b = b;
    e->book = current_book();
    e->owner = task_current()->id;
    e->heap_buf = copy;
    e->heap_bytes = byte_len;

    if (kind == DOC_SEA_MESH && sm)
    {
        e->sea_mesh = *sm;
        e->sea_mesh.tris = (doc_sea_tri_t *)copy;
        e->sea_mesh.tri_cap = sm->tri_count;
        e->sea_mesh.ext = (0);
    }
    else if (kind == DOC_SOUND && snd)
    {
        e->sound = *snd;
        e->sound.pcm = (i16 *)copy;
    }
    else if (kind == DOC_TEX && tx)
    {
        e->tex = *tx;
        e->tex.pixels = (u32 *)copy;
    }

    dbg_printf("DOC:PUT %s id=%u kind=%u bytes=%u owner=%u\r\n", name, id, kind, byte_len, e->owner);
    return id;
}

u32 doc_put(const char *name, u32 kind, const void *data)
{
    if (kind == DOC_SEA_MESH)
    {
        if (!data || !pmm_is_ram_range((u64)data, sizeof(doc_sea_mesh_t))) return 0;
        const doc_sea_mesh_t *sm = (const doc_sea_mesh_t *)data;
        if (!sm->tris || sm->tri_count == 0 || sm->tri_count > 65536u) return 0;
        u32 bytes = sm->tri_count * (u32)sizeof(doc_sea_tri_t);
        if (!pmm_is_ram_range((u64)sm->tris, bytes)) return 0;
        return _publish_heap(name, DOC_SEA_MESH, sm->tri_count, 0, sm->tris, bytes, sm, 0, 0);
    }
    if (kind == DOC_SOUND)
    {
        if (!data || !pmm_is_ram_range((u64)data, sizeof(doc_sound_t))) return 0;
        const doc_sound_t *snd = (const doc_sound_t *)data;
        if (!snd->pcm || snd->frames == 0 || snd->rate < 4000 || snd->rate > 192000 ||
            (snd->channels != 1 && snd->channels != 2)) return 0;
        u64 bytes64 = (u64)snd->frames * (u64)snd->channels * 2u;
        if (bytes64 == 0 || bytes64 > DOC_HEAP_MAX || !pmm_is_ram_range((u64)snd->pcm, bytes64)) return 0;
        return _publish_heap(name, DOC_SOUND, snd->frames, snd->rate, snd->pcm, (u32)bytes64, 0, snd, 0);
    }
    if (kind == DOC_TEX)
    {
        if (!data || !pmm_is_ram_range((u64)data, sizeof(doc_tex_t))) return 0;
        const doc_tex_t *tx = (const doc_tex_t *)data;
        if (!tx->pixels || tx->w == 0 || tx->h == 0 || tx->w > 1024 || tx->h > 1024) return 0;
        u64 bytes64 = (u64)tx->w * (u64)tx->h * 4u;
        if (bytes64 > DOC_HEAP_MAX || !pmm_is_ram_range((u64)tx->pixels, bytes64)) return 0;
        return _publish_heap(name, DOC_TEX, tx->w, tx->h, tx->pixels, (u32)bytes64, 0, 0, tx);
    }
    if (!identifier(name) || !data || !pmm_is_ram_range((u64)data,
        kind==DOC_MESH ? 24 : kind<=DOC_WAVE ? 16 : 1)) return 0;
    doc_value_t *v=calloc(1,sizeof(*v));
    if (!v) return 0;
    strcpy(v->name,name);
    v->kind=kind;
    if (kind==DOC_SPRITE)
    {
        const para_sprite_t *s=data;
        v->a=s->w; v->b=s->h; v->flags=s->flags;
        if (s->pixels && valid(v) && pmm_is_ram_range((u64)s->pixels,v->a*v->b*4)) memcpy(v->pixels,s->pixels,v->a*v->b*4);
        else v->kind=0;
    }
    else if (kind==DOC_WAVE)
    {
        const doc_wave_t *w=data;
        v->a=w->count; v->b=w->rate;
        if (w->samples && valid(v) && pmm_is_ram_range((u64)w->samples,v->a*2)) memcpy(v->samples,w->samples,v->a*2);
        else v->kind=0;
    }
    else if (kind==DOC_MESH)
    {
        const para_mesh3d_t *m=data;
        v->a=m->vert_count; v->b=m->tri_count; v->flags=m->flags;
        if (m->verts && m->tris && v->a<=64 && v->b<=64 &&
            pmm_is_ram_range((u64)m->verts,v->a*8) && pmm_is_ram_range((u64)m->tris,v->b*12))
        {
            memcpy(v->verts,m->verts,v->a*8);
            memcpy(v->tris,m->tris,v->b*12);
        }
        else v->kind=0;
    }
    else if ((kind==DOC_TEXT || kind==DOC_LINK) && strlen(data)<DOC_BYTES) strcpy(v->text,data);
    else v->kind=0;
    u32 id=publish(v);
    free(v);
    return id;
}

/* Scrollback references a slot and strip number. The upper 32 bits are
 * exclusively Fool history IDs. Never derive dispatch from visible text. */
const u32 *doc_strip(u64 tag, u32 height)
{
    if ((tag>>16)!=0x4000 || !height) return 0;
    u32 slot=(tag>>8)&255, y=(tag&255)*height;
    return slot<SLOTS && y+height<=DOC_H ? entries[slot].image+y*DOC_W : 0;
}

u32 doc_show(const char *name)
{
    u32 id=doc_id(name);
    if (!id) return 0;
    entry_t *e=&entries[id-1];
    doc_value_t *v=&e->v;
    const char *labels[]={"","sprite","mesh","wave","text","link","","","","sea_mesh","sound","tex"};
    const char *lbl = (v->kind < 12 && labels[v->kind][0]) ? labels[v->kind] : "asset";
    printf("[%s #%u %s %u x %u task %u]",lbl,id,name,v->a,v->b,e->owner);
    u64 tag=0x40000000u | ((id-1)<<8);
    if (v->kind>=DOC_TEXT && v->kind<=DOC_ERROR) printf(" %s",v->text);
    bool inline_view=!task_current()->sink[task_current()->active_chan].emit;
    if (inline_view) con_bind_source(con_get_cy(),tag|255);
    printf("\n");
    if (inline_view && (v->kind<=DOC_WAVE || v->kind==DOC_SEA_MESH))
    {
        canvas_t sub={.buf=e->image,.w=DOC_W,.h=DOC_H,.stride=DOC_W};
        memset(e->image,0,sizeof(e->image));
        if (v->kind==DOC_SEA_MESH)
        {
            doc_draw_sea_mesh(&sub,0,0,DOC_W,DOC_H,0,e->sea_mesh.tris,e->sea_mesh.tri_count,28,20,220);
        }
        else
        {
            doc_preview(v,&sub);
        }
        for (u32 y=0;y<DOC_H/FONT_CELL_H;++y)
        {
            con_bind_source(con_get_cy(),tag|y);
            printf("\n");
        }
    }
    dbg_printf("DOC:SHOW %s\r\n",name);
    return id;
}

u32 doc_follow(u64 tag)
{
    if ((tag>>16)!=0x4000 || ((tag>>8)&255)>=SLOTS) return 0;
    entry_t *e=&entries[(tag>>8)&255];
    if (e->book!=current_book()) return 0;
    if (e->v.kind==DOC_WAVE) return doc_play(e->v.name);
    return doc_show(e->v.kind==DOC_LINK ? e->v.text : e->v.name);
}

/* Opt-in transcript, separate bounded storage so a chatty task cannot
 * evict assets. A source number is a backlink, never executable authority. */
typedef struct { u32 book, kind, source, len; char text[1024]; } record_t;
static record_t records[EVENTS];
static u32 seq, source, writer;
static bool listing;
static record_t *pending;

static void record(u32 kind, const char *text)
{
    pending=&records[seq++%EVENTS];
    pending->kind=kind;
    pending->book=current_book();
    pending->source=source;
    pending->len=0;
    pending->text[0]=0;
    while (*text)
    {
        if (pending->len==sizeof(pending->text)-1) { record(kind,text); return; }
        pending->text[pending->len++]=*text++;
        pending->text[pending->len]=0;
    }
}

void doc_prompt(void) { writer=0; pending=0; }

bool doc_submission(doc_source_t *slot, const char *text, u32 id, bool note)
{
    char *copy=malloc(strlen(text)+1);
    if (!copy) return false;
    strcpy(copy,text);
    free(slot->text);
    *slot=(doc_source_t){id,current_book(),note ? DOC_TEXT : DOC_SOURCE,copy};
    source=id;
    writer=task_current()->id;
    if (slot->book) record(slot->kind,text);
    pending=0;
    return true;
}

void doc_capture(char c)
{
    task_t *t=task_current();
    if (listing || !t || !writer || writer!=t->id || !t->doc_book || c=='\r') return;
    u32 kind=t->active_chan==TASK_CHAN_ERR ? DOC_ERROR : DOC_OUTPUT;
    if (c=='\n' && !pending) return;
    if (!pending || pending->kind!=kind || pending->book!=t->doc_book || pending->len>=1023) record(kind,"");
    if (c=='\n') { pending=0; return; }
    pending->text[pending->len++]=c;
    pending->text[pending->len]=0;
}

/* Replay as inert output. In particular a restored source number is not
 * a binding into this boot's history ring. */
u32 doc_list(void)
{
    u32 count=0, book=current_book();
    listing=true;
    for (u32 i=seq>EVENTS ? seq-EVENTS : 0; i<seq; ++i)
    {
        record_t *r=&records[i%EVENTS];
        if (r->book!=book) continue;
        const char *type=r->kind==DOC_TEXT ? "note" : r->kind==DOC_SOURCE ? "source" :
                         r->kind==DOC_ERROR ? "diagnostic" : "output";
        printf("[%s %u] %s\n",type,r->source,r->text);
        ++count;
    }
    for (u32 i=0;i<SLOTS;++i)
    {
        entry_t *e=&entries[i];
        if (e->book==book && e->v.kind)
        {
            printf("#%u %s type %u task %u\n",i+1,e->v.name,e->v.kind,e->owner);
            ++count;
        }
    }
    listing=false;
    return count;
}

/* Text fields are escaped inside line comments. In particular neither a
 * newline nor a fake drawer directive in output can introduce a new object. */
static bool comment(doc_buffer_t *buf, const char *key, u32 kind, u32 ref, const char *text)
{
    char *line=malloc(3*strlen(text)+128);
    if (!line) return false;
    snprintf(line,128,"// @doc %s %u %u ",key,kind,ref);
    char *p=line+strlen(line);
    const char *hex="0123456789ABCDEF";
    for (;*text;text++)
    {
        u8 c=*text;
        if (c<' ' || c>=127 || c=='%' || c=='@' || c=='\\' || c=='_' || c=='[')
        {
            *p++='%'; *p++=hex[c>>4]; *p++=hex[c&15];
        }
        else *p++=c;
    }
    *p=0;
    bool ok=doc_append(buf,line);
    free(line);
    return ok;
}

static bool number(char **p, u32 *n)
{
    *n=0;
    if (**p<'0' || **p>'9') return false;
    while (**p>='0' && **p<='9')
    {
        u64 next=(u64)*n*10+(*(*p)++-'0');
        if (next>0xffffffffu) return false;
        *n=next;
    }
    return *(*p)++==' ';
}

static bool parse_comment(char *s, doc_value_t *v)
{
    u32 n=0;
    while (*s && *s!=' ' && n<47) v->name[n++]=*s++;
    if (*s++!=' ' || !number(&s,&v->kind) || !number(&s,&v->b)) return false;
    n=0;
    while (*s)
    {
        if (n>=DOC_BYTES-1) return false;
        if (*s == '%')
        {
            i32 hi = doc_hex_nibble(s[1]);
            i32 lo = (hi >= 0) ? doc_hex_nibble(s[2]) : -1;
            if (hi < 0 || lo < 0)
            {
                return false;
            }
            v->text[n] = (char)((hi << 4) | lo);
            if (!v->text[n++])
            {
                return false;
            }
            s += 3;
        }
        else v->text[n++]=*s++;
    }
    return true;
}

/* Create only. Paradise owns interactive overwrite confirmation. */
u32 doc_save(const char *path)
{
    if (!path || *path!='/') return 0;
    u32 mount=fpfs_mount_generation(), book=current_book();
    doc_buffer_t *buf=doc_buffer_create();
    if (!buf) return 0;
    bool ok=doc_append(buf,"#include \"/lib/gfx/assets.mosl\"");
    bool has_sea_mesh = false;
    for (u32 i = 0; i < SLOTS; ++i)
    {
        if (entries[i].book == book && entries[i].v.kind == DOC_SEA_MESH &&
            entries[i].sea_mesh.tris && entries[i].sea_mesh.tri_count > 0 &&
            entries[i].sea_mesh.tri_count <= 2048u)
        {
            has_sea_mesh = true;
            break;
        }
    }
    if (ok && has_sea_mesh)
    {
        ok = doc_append(buf, "#include \"/lib/sea/mesh.mosl\"");
    }
    for (u32 i=seq>EVENTS ? seq-EVENTS : 0; ok && i<seq; ++i)
    {
        record_t *r=&records[i%EVENTS];
        if (r->book==book) ok=comment(buf,"-",r->kind,r->source,r->text);
    }
    for (u32 i=0; ok && i<SLOTS; ++i)
    {
        doc_value_t *v=&entries[i].v;
        if (!v->kind || entries[i].book!=book) continue;
        if (v->kind == DOC_SEA_MESH || v->kind == DOC_SOUND || v->kind == DOC_TEX)
        {
            if (v->kind == DOC_SEA_MESH && entries[i].sea_mesh.tris &&
                entries[i].sea_mesh.tri_count > 0 && entries[i].sea_mesh.tri_count <= 2048u)
            {
                u32 row = buf->line_count - 1;
                u32 start = row;
                doc_emit_seamesh_block(0, buf, &row, v->name, &entries[i].sea_mesh);
                ok = (row > start);
            }
            continue;
        }
        ok=valid(v);
        if (ok && v->kind>=DOC_TEXT)
        {
            ok=comment(buf,v->name,v->kind,0,v->text);
            if (ok && v->kind==DOC_LINK)
            {
                char link[96];
                snprintf(link,sizeof(link),"// [Asset: %s]",v->text);
                ok=doc_append(buf,link);
            }
        }
        else if (ok)
        {
            ok=comment(buf,v->name,v->kind,v->kind==DOC_WAVE ? v->b : v->flags,"") && doc_emit(buf,v);
        }
    }
    if (ok) ok=doc_save_fpfs(buf,path,mount,0)==0;
    doc_buffer_destroy(buf);
    return ok;
}

u32 doc_open(const char *path)
{
    doc_buffer_t *buf=doc_buffer_create();
    if (!buf) return 0;
    doc_value_t **items=calloc(SLOTS+1,sizeof(*items));
    record_t *history=calloc(EVENTS,sizeof(*history));
    u32 lines=0;
    bool ok=items && history && path && doc_load_fpfs(buf,path);
    u32 count=0, free_slots=0;
    for (u32 i=0;i<SLOTS;++i) if (!entries[i].v.kind) ++free_slots;
    for (u32 i=0;ok && i<buf->line_count;i++)
    {
        ed_line_t *ln=buf->lines[i];
        bool meta=!strncmp(ln->text,"// @doc ",8);
        if (!meta && (!ln->drawer_kind ||
            ln->drawer_kind == ED_DRAWER_SEA_MESH ||
            ln->drawer_kind == ED_DRAWER_ASSET))
        {
            continue;
        }
        if (count==SLOTS && strncmp(ln->text,"// @doc - ",10)) { ok=false; break; }
        doc_value_t *v=items[count++]=calloc(1,sizeof(*v));
        if (!v) { ok=false; break; }
        if (meta)
        {
            if (!parse_comment(ln->text+8,v)) { ok=false; break; }
            if (!strcmp(v->name,"-"))
            {
                if (lines==EVENTS || strlen(v->text)>=1024 ||
                    (v->kind!=DOC_TEXT && (v->kind<DOC_SOURCE || v->kind>DOC_ERROR)))
                { ok=false; break; }
                record_t *r=&history[lines++];
                r->kind=v->kind;
                r->book=current_book();
                r->source=v->b;
                strcpy(r->text,v->text);
                r->len=strlen(r->text);
                free(v); items[--count]=0;
                continue;
            }
            if (v->kind<=DOC_WAVE)
            {
                char name[48];
                strcpy(name,v->name);
                u32 kind=v->kind, attr=v->b;
                ok=++i<buf->line_count && doc_decode(buf,i,v) && kind==v->kind && !strcmp(name,v->name);
                if (kind==DOC_WAVE) v->b=attr;
                else v->flags=attr;
            }
        }
        else ok=doc_decode(buf,i,v);
        u32 old=doc_kind(v->name);
        if (!valid(v) || (old && old!=v->kind) || (!old && !free_slots)) ok=false;
        if (!old && free_slots) --free_slots;
        for (u32 j=0;j+1<count;j++) if (!strcmp(items[j]->name,v->name)) ok=false;
    }
    if (ok) for (u32 i=0;i<count;i++) if (!publish(items[i])) ok=false;
    for (u32 i=0;i<count;i++) free(items[i]);
    if (ok && lines)
    {
        pending=0;
        for (u32 i=0;i<lines;i++) records[seq++%EVENTS]=history[i];
        dbg_printf("DOC:RESTORE records=%u\r\n",lines);
    }
    free(history);
    free(items);
    doc_buffer_destroy(buf);
    return ok && (count || lines);
}

typedef struct __attribute__((packed)) {
    char riff[4]; u32 size; char format[8]; u32 fmt;
    u16 pcm, channels; u32 rate, bytes; u16 align, bits; char data[4]; u32 len;
} wav_t;

/* The HDA controller reads directly from RAM after the caller returns. */
u32 doc_play(const char *name)
{
    static u8 audio[DOC_BYTES+44] __attribute__((aligned(128)));
    u32 id=doc_id(name);
    if (!id) return 0;
    entry_t *e=&entries[id-1];
    if (e->v.kind==DOC_SOUND && e->sound.pcm && e->sound.frames>0)
    {
        u32 ch = (e->sound.channels == 2) ? 2u : 1u;
        u32 n = e->sound.frames * ch * 2u;
        if (n > DOC_BYTES) n = DOC_BYTES;
        wav_t head={"RIFF",36+n,"WAVEfmt ",16,1,(u16)ch,e->sound.rate,e->sound.rate*ch*2u,(u16)(ch*2u),16,"data",n};
        hda_stop();
        memcpy(audio,&head,44);
        memcpy(audio+44,e->sound.pcm,n);
        return hda_play_wav(audio,n+44)==0;
    }
    if (e->v.kind!=DOC_WAVE) return 0;
    doc_value_t *v=&e->v;
    u32 n=v->a*2;
    wav_t head={"RIFF",36+n,"WAVEfmt ",16,1,1,v->b,v->b*2,2,16,"data",n};
    hda_stop();
    memcpy(audio,&head,44);
    memcpy(audio+44,v->samples,n);
    return hda_play_wav(audio,n+44)==0;
}

static void rgba(u8 *p)
{
    u8 temp=p[0]; p[0]=p[2]; p[2]=temp;
}

u32 doc_export(const char *name, const char *path)
{
    u32 id=doc_id(name), gen=fpfs_mount_generation();
    if (!id || !path) return 0;
    doc_value_t *v=&entries[id-1].v;
    if (!valid(v)) return 0;
    u8 *data=malloc(DOC_BYTES+44);
    if (!data) return 0;
    u32 n=0;
    if (v->kind==DOC_SPRITE)
    {
        if (v->a!=v->b) { memcpy(data,"SPR1",4); data[4]=v->a; data[5]=v->b; n=6; }
        memcpy(data+n,v->pixels,v->a*v->b*4);
        for (u32 i=0;i<v->a*v->b;i++,n+=4) rgba(data+n);
    }
    if (v->kind==DOC_WAVE)
    {
        n=v->a*2;
        wav_t head={"RIFF",36+n,"WAVEfmt ",16,1,1,v->b,v->b*2,2,16,"data",n};
        memcpy(data,&head,44); memcpy(data+44,v->samples,n); n+=44;
    }
    if (v->kind==DOC_MESH)
    {
        memcpy(data,"MSH1",4); data[4]=v->a; data[5]=v->b;
        memcpy(data+6,v->verts,v->a*8);
        memcpy(data+6+v->a*8,v->tris,v->b*12);
        n=6+v->a*8+v->b*12;
    }
    bool ok=n && fpfs_save_path_if(path,data,n,gen,0)==0;
    dbg_printf("DOC:EXPORT %s size=%u ok=%u\r\n",path,n,(u32)ok);
    free(data);
    return ok;
}

u32 doc_import(const char *name, const char *path, u32 kind)
{
    fpfs_dirent_t ent;
    u32 gen=fpfs_mount_generation();
    if (!identifier(name) || !path || fpfs_resolve_path(path,0,0,&ent) || (ent.flags&FPFS_FLAG_DIR) ||
        ent.size>DOC_BYTES+44 || ent.size<4) return 0;
    u32 n=ent.size, id=0;
    u8 *data=malloc(n);
    doc_value_t *v=calloc(1,sizeof(*v));
    if (!v || !data || fpfs_read(&ent,data,n)!=(int)n || gen!=fpfs_mount_generation()) goto done;
    v->kind=kind;
    strcpy(v->name,name);
    if (kind==DOC_SPRITE)
    {
        u32 off=0;
        if (n%4==2 && !memcmp(data,"SPR1",4)) { off=6; v->a=data[4]; v->b=data[5]; }
        else for (u32 d=1; d<=64; ++d) if (4*d*d==n) v->a=v->b=d;
        if (!valid(v) || n!=off+4*v->a*v->b) goto done;
        for (u32 i=off;i<n;i+=4) rgba(data+i);
        memcpy(v->pixels,data+off,n-off);
    }
    else if (kind==DOC_WAVE && n>=44)
    {
        wav_t *h=(wav_t *)data;
        if (memcmp(h->riff,"RIFF",4) || memcmp(h->format,"WAVEfmt ",8) || memcmp(h->data,"data",4) ||
            h->fmt!=16 || h->channels!=1 || h->pcm!=1 || h->bits!=16 || h->align!=2 ||
            h->size!=n-8 || h->len!=n-44 || n%2 || h->bytes!=h->rate*2) goto done;
        v->a=h->len/2; v->b=h->rate;
        memcpy(v->samples,data+44,n-44);
    }
    else if (kind==DOC_MESH && n>=6 && !memcmp(data,"MSH1",4))
    {
        v->a=data[4]; v->b=data[5];
        if (v->a>64 || v->b>64 || n!=6+v->a*8+v->b*12) goto done;
        memcpy(v->verts,data+6,v->a*8); memcpy(v->tris,data+6+v->a*8,v->b*12);
    }
    else goto done;
    id=publish(v);
done:
    free(data); free(v);
    return id;
}
