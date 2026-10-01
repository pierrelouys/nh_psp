
#include "app.h"

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    return p;
}

static const char *find_key(const char *begin, const char *end, const char *key) {
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    size_t n = strlen(needle);
    for (const char *p = begin; p + n <= end; ++p) {
        if (*p == '"' && strncmp(p, needle, n) == 0) return p;
    }
    return NULL;
}

static const char *find_key_value(const char *begin, const char *end, const char *key) {
    const char *p = find_key(begin, end, key);
    if (!p) return NULL;
    p += strlen(key) + 2;
    p = strchr(p, ':');
    if (!p || p >= end) return NULL;
    return skip_ws(p + 1);
}

static void utf8_put(char *out, size_t cap, size_t *w, unsigned int cp) {
    if (!out || !w || *w + 1 >= cap) return;
    if (cp < 0x80) out[(*w)++] = (char)cp;
    else if (cp < 0x800 && *w + 2 < cap) {
        out[(*w)++] = (char)(0xC0 | (cp >> 6));
        out[(*w)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000 && *w + 3 < cap) {
        out[(*w)++] = (char)(0xE0 | (cp >> 12));
        out[(*w)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*w)++] = (char)(0x80 | (cp & 0x3F));
    } else if (*w + 4 < cap) {
        out[(*w)++] = (char)(0xF0 | (cp >> 18));
        out[(*w)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*w)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*w)++] = (char)(0x80 | (cp & 0x3F));
    }
}

static unsigned int hex4(const char *p) {
    unsigned int v=0;
    for(int i=0;i<4;i++){
        char c=p[i]; unsigned int d;
        if(c>='0'&&c<='9') d=(unsigned int)(c-'0');
        else if(c>='a'&&c<='f') d=(unsigned int)(c-'a'+10);
        else if(c>='A'&&c<='F') d=(unsigned int)(c-'A'+10);
        else return 0xFFFFFFFFu;
        v=(v<<4)|d;
    }
    return v;
}

static int json_string_range(const char *begin, const char *end, const char *key,
                             char *out, size_t cap) {
    const char *p = find_key_value(begin, end, key);
    if (!p || p >= end || *p != '"' || cap == 0) return 0;
    ++p; size_t w=0;
    while (p < end && *p && *p != '"') {
        unsigned char c=(unsigned char)*p++;
        if(c=='\\' && p<end){
            c=(unsigned char)*p++;
            if(c=='n') utf8_put(out,cap,&w,'\n');
            else if(c=='r') utf8_put(out,cap,&w,'\r');
            else if(c=='t') utf8_put(out,cap,&w,'\t');
            else if(c=='b') utf8_put(out,cap,&w,'\b');
            else if(c=='f') utf8_put(out,cap,&w,'\f');
            else if(c=='u' && p+4<=end){
                unsigned int cp=hex4(p); p+=4;
                if(cp!=0xFFFFFFFFu){
                    if(cp>=0xD800u&&cp<=0xDBFFu && p+6<=end && p[0]=='\\' && p[1]=='u'){
                        unsigned int lo=hex4(p+2);
                        if(lo>=0xDC00u&&lo<=0xDFFFu){p+=6;cp=0x10000u+((cp-0xD800u)<<10)+(lo-0xDC00u);}
                    }
                    utf8_put(out,cap,&w,cp);
                }
            } else utf8_put(out,cap,&w,c);
        } else {
            if (c < 0x80) utf8_put(out,cap,&w,c);
            else if ((c & 0xE0) == 0xC0 && p < end) { utf8_put(out,cap,&w,((unsigned int)(c&0x1F)<<6)|((unsigned int)(*p++ )&0x3F)); }
            else if ((c & 0xF0) == 0xE0 && p+1 < end) { unsigned int cp=((unsigned int)(c&0x0F)<<12)|((unsigned int)(p[0]&0x3F)<<6)|((unsigned int)(p[1]&0x3F)); p+=2; utf8_put(out,cap,&w,cp); }
            else if ((c & 0xF8) == 0xF0 && p+2 < end) { unsigned int cp=((unsigned int)(c&7)<<18)|((unsigned int)(p[0]&0x3F)<<12)|((unsigned int)(p[1]&0x3F)<<6)|(unsigned int)(p[2]&0x3F); p+=3; utf8_put(out,cap,&w,cp); }
            else utf8_put(out,cap,&w,'?');
        }
    }
    out[w]=0; return 1;
}

static int json_int_range(const char *begin, const char *end, const char *key, int *out) {
    const char *p = find_key_value(begin, end, key);
    if (!p || p >= end) return 0;
    char *q;
    long v = strtol(p, &q, 10);
    if (q == p) return 0;
    *out = (int)v;
    return 1;
}

/* nHentai currently serializes media_id as a JSON string (e.g. "1234567"),
   while some older responses used a number. Accept both forms. */
static int json_int_or_string_range(const char *begin, const char *end, const char *key, int *out) {
    const char *p = find_key_value(begin, end, key);
    if (!p || p >= end) return 0;
    if (*p == '"') {
        ++p;
        char buf[24];
        size_t n = 0;
        while (p < end && *p && *p != '"' && n + 1 < sizeof(buf)) {
            if (*p >= '0' && *p <= '9') buf[n++] = *p;
            else if (*p == '\\' && p + 1 < end) { ++p; if (*p >= '0' && *p <= '9') buf[n++] = *p; }
            ++p;
        }
        buf[n] = 0;
        if (!n) return 0;
        *out = (int)strtol(buf, NULL, 10);
        return *out > 0;
    }
    return json_int_range(begin, end, key, out);
}

static const char *object_end(const char *p, const char *end) {
    if (p >= end || *p != '{') return NULL;
    int depth = 0, string = 0, esc = 0;
    for (; p < end; ++p) {
        char c = *p;
        if (string) {
            if (esc) esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == '"') string = 0;
            continue;
        }
        if (c == '"') string = 1;
        else if (c == '{') depth++;
        else if (c == '}') {
            depth--;
            if (depth == 0) return p + 1;
        }
    }
    return NULL;
}

static const char *find_array(const char *begin, const char *end, const char *key) {
    const char *p = find_key_value(begin, end, key);
    if (!p || p >= end || *p != '[') return NULL;
    return p + 1;
}

static char url_extension_type(const char *url) {
    if (!url) return 0;
    const char *q = strrchr(url, '.');
    if (!q || !q[1]) return 0;
    if (q[1]=='j' && q[2]=='p' && q[3]=='g') return 'j';
    if (q[1]=='p' && q[2]=='n' && q[3]=='g') return 'p';
    if (q[1]=='g' && q[2]=='i' && q[3]=='f') return 'g';
    if (q[1]=='w' && q[2]=='e' && q[3]=='b' && q[4]=='p') return 'w';
    if (q[1]=='b' && q[2]=='m' && q[3]=='p') return 'b';
    return 0;
}

static const char *image_ext_local(char t) {
    switch (t) {
        case 'p': return "png";
        case 'g': return "gif";
        case 'w': return "webp";
        case 'b': return "bmp";
        default: return "jpg";
    }
}

static int parse_image_type_at(const char *object, const char *end, char *out_type) {
    /* The API already gives us the real filenames.  Use the extension from
       the image path instead of maintaining a separate type mapping. */
    char path[256];
    if(json_string_range(object,end,"path",path,sizeof(path))) {
        char t=url_extension_type(path);
        if(t) {
            *out_type=t;
            return 1;
        }
    }

    /* Keep thumbnail as a fallback for response shapes that only expose the
       thumbnail filename. Its extension identifies the same image format. */
    if(json_string_range(object,end,"thumbnail",path,sizeof(path))) {
        char t=url_extension_type(path);
        if(t) {
            *out_type=t;
            return 1;
        }
    }

    return 0;
}

static int parse_gallery_object(const char *begin, const char *end, Gallery *g) {
    memset(g,0,sizeof(*g));
    if(!json_int_or_string_range(begin,end,"id",&g->id)) return 0;
    json_int_or_string_range(begin,end,"media_id",&g->media_id);

    if(!json_string_range(begin,end,"english_title",g->title,sizeof(g->title))) {
        const char *title=find_key(begin,end,"title");
        if(title){
            const char *tv=find_key_value(title,end,"title");
            const char *te=tv ? object_end(tv,end) : object_end(title+1,end);
            if(te){
                json_string_range(title,te,"english",g->title,sizeof(g->title));
                if(!g->title[0]) json_string_range(title,te,"pretty",g->title,sizeof(g->title));
                if(!g->title[0]) json_string_range(title,te,"japanese",g->title,sizeof(g->title));
            }
            if(!g->title[0]) json_string_range(begin,end,"title",g->title,sizeof(g->title));
        }
    }
    if(!g->title[0]) snprintf(g->title,sizeof(g->title),"Gallery %d",g->id);

    /*
     * List responses normally contain:
     *   "images":{"thumbnail":{"t":"w",...}}
     * and some older/search-style responses contain:
     *   "thumbnail":{"s":"...thumb.webp",...}
     *
     * The image type is authoritative.  The URL extension is a useful
     * secondary source because it is already the server's concrete answer.
     */
    const char *thumb_key=find_key(begin,end,"thumbnail");
    if(thumb_key){
        const char *tv=find_key_value(thumb_key,end,"thumbnail");
        if(tv && *tv=='{'){
            const char *te=object_end(tv,end);
            if(te){
                char t=0;
                if(parse_image_type_at(tv,te,&t)) g->thumb_type=t;
                json_string_range(tv,te,"s",g->thumb_url,sizeof(g->thumb_url));
                if(!g->thumb_url[0]) json_string_range(tv,te,"url",g->thumb_url,sizeof(g->thumb_url));
                if(!g->thumb_url[0]) json_string_range(tv,te,"path",g->thumb_url,sizeof(g->thumb_url));
                if(!g->thumb_type) g->thumb_type=url_extension_type(g->thumb_url);
            }
        }
    }

    const char *images_key=find_key(begin,end,"images");
    if(images_key){
        const char *images=find_key_value(images_key,end,"images");
        const char *ie=(images && *images=='{') ? object_end(images,end) : NULL;
        if(ie){
            /* Find thumbnail only inside the images object. */
            const char *thumb2=find_key_value(images,ie,"thumbnail");
            if(thumb2 && *thumb2=='{'){
                const char *te=object_end(thumb2,ie);
                if(te){
                    char t=0;
                    if(parse_image_type_at(thumb2,te,&t)) g->thumb_type=t;
                    if(!g->thumb_url[0]) json_string_range(thumb2,te,"s",g->thumb_url,sizeof(g->thumb_url));
                    if(!g->thumb_url[0]) json_string_range(thumb2,te,"url",g->thumb_url,sizeof(g->thumb_url));
                    if(!g->thumb_type) g->thumb_type=url_extension_type(g->thumb_url);
                }
            }
        }
    }

    /* If the API gave us an actual thumbnail URL, trust its extension. */
    if(!g->thumb_type) g->thumb_type=url_extension_type(g->thumb_url);

    /* Build the canonical thumbnail URL from the authoritative type. */
    if(g->media_id>0 && g->thumb_type){
        snprintf(g->thumb_url,sizeof(g->thumb_url),
                 "https://t.nhentai.net/galleries/%d/thumb.%s",
                 g->media_id,image_ext_local(g->thumb_type));
    }

    return g->id>0 && g->media_id>0;
}

int json_parse_gallery_list(const char *json, Gallery *out, int max) {
    const char *end = json + strlen(json);
    const char *p = find_array(json, end, "result");
    if (!p) p = find_array(json, end, "results");
    if (!p) {
        p = json;
        while (p < end && *p != '[') ++p;
        if (p < end) ++p;
    }

    int count = 0;
    while (p < end && count < max) {
        while (p < end && *p != '{' && *p != ']') ++p;
        if (p >= end || *p == ']') break;
        const char *e = object_end(p, end);
        if (!e) break;
        if (parse_gallery_object(p, e, &out[count])) count++;
        p = e;
    }
    return count;
}

int json_parse_gallery(const char *json, GalleryInfo *info) {
    const char *end = json + strlen(json);
    memset(info, 0, sizeof(*info));

    json_int_or_string_range(json, end, "media_id", &info->media_id);
    json_int_range(json, end, "num_pages", &info->num_pages);

    const char *title = find_key(json, end, "title");
    if (title) {
        const char *tv=find_key_value(title,end,"title");
        const char *te = (tv && *tv=='{') ? object_end(tv,end) : object_end(title+1,end);
        if (te) {
            json_string_range(title, te, "english", info->title, sizeof(info->title));
            if (!info->title[0]) json_string_range(title, te, "pretty", info->title, sizeof(info->title));
            if (!info->title[0]) json_string_range(title, te, "japanese", info->title, sizeof(info->title));
        }
    }
    if (!info->title[0]) json_string_range(json, end, "english_title", info->title, sizeof(info->title));

    /*
     * Parse image metadata from the gallery response. Depending on the API
     * response shape, page types are either in images.pages[].t or in the
     * page object's path (pages[].path). In both cases the API value is
     * authoritative: j=jpg, p=png, g=gif, w=webp, b=bmp.
     */
    const char *images_key=find_key(json,end,"images");
    const char *images=images_key ? find_key_value(images_key,end,"images") : NULL;
    const char *ie=(images && *images=='{') ? object_end(images,end) : NULL;

    if(images && ie){
        const char *pages=find_key_value(images,ie,"pages");
        if(pages && *pages=='['){
            const char *p=pages+1;
            int i=0;
            while(p<ie && i<(int)sizeof(info->page_types)-1){
                while(p<ie && *p!='{' && *p!=']') ++p;
                if(p>=ie || *p==']') break;
                const char *e=object_end(p,ie);
                if(!e) break;
                char t=0;
                if(parse_image_type_at(p,e,&t) && t) info->page_types[i++]=t;
                else info->page_types[i++]='?';
                p=e;
            }
            info->page_types[i]=0;
            if(info->num_pages<=0) info->num_pages=i;
        }

        const char *cover=find_key_value(images,ie,"cover");
        if(cover && *cover=='{'){
            const char *ce=object_end(cover,ie);
            if(ce){
                char t=0;
                if(parse_image_type_at(cover,ce,&t) && t) info->cover_type=t;
            }
        }
        if(!info->cover_type && info->page_types[0])
            info->cover_type=info->page_types[0];
    }

    /* Some /api/v2/gallery responses (including the response currently
       returned by nhentai.net) expose the pages array at the top level:
         "pages":[{"number":1,"path":"galleries/.../1.png",...}, ...]
       If the images.pages form above was absent, derive each page type from
       that API-provided path.  Never turn a missing type into JPG here. */
    if(!info->page_types[0]){
        const char *pages=find_key_value(json,end,"pages");
        if(pages && *pages=='['){
            const char *p=pages+1;
            int i=0;
            while(p<end && i<(int)sizeof(info->page_types)-1){
                while(p<end && *p!='{' && *p!=']') ++p;
                if(p>=end || *p==']') break;
                const char *e=object_end(p,end);
                if(!e) break;
                char t=0;
                if(parse_image_type_at(p,e,&t) && t) info->page_types[i++]=t;
                else info->page_types[i++]='?';
                p=e;
            }
            info->page_types[i]=0;
            if(info->num_pages<=0) info->num_pages=i;
            if(!info->cover_type && info->page_types[0])
                info->cover_type=info->page_types[0];
        }
    }

    if(info->num_pages<=0) return 0;
    return info->media_id>0;
}
