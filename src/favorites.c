/* Local favorites: gallery ids, one per line, in <data dir>/favorites.txt.
 * Nothing leaves the device. Newest favorite is last in the file. */
#include "app.h"

#define FAV_MAX 1024

static int g_ids[FAV_MAX];
static int g_count;
static int g_loaded;

static void fav_load(void){
    if(g_loaded)return;
    g_loaded=1;g_count=0;
    FILE *fp=fopen(nh_path("favorites.txt"),"rb");
    if(!fp)return;
    char line[32];
    while(g_count<FAV_MAX&&fgets(line,sizeof(line),fp)){
        int id=atoi(line);
        if(id>0)g_ids[g_count++]=id;
    }
    fclose(fp);
}
static void fav_save(void){
    FILE *fp=fopen(nh_path("favorites.txt"),"wb");
    if(!fp)return;
    for(int i=0;i<g_count;i++)fprintf(fp,"%d\n",g_ids[i]);
    fclose(fp);
}
int fav_has(int id){
    fav_load();
    for(int i=0;i<g_count;i++)if(g_ids[i]==id)return 1;
    return 0;
}
int fav_count(void){fav_load();return g_count;}
int fav_get(int index){fav_load();return(index>=0&&index<g_count)?g_ids[index]:0;}
/* Like fav_toggle, but removing asks first. Returns 1 if now a favorite. */
int fav_toggle_confirm(int id){
    if(fav_has(id)){
        if(ui_error_choice("Remove from favorites?\n\n" SYM_CROSS " yes   " SYM_TRIANGLE " no")==PSP_CTRL_CROSS)return fav_toggle(id);
        return 1;
    }
    return fav_toggle(id);
}
/* Toggles and saves. Returns 1 if the gallery is now a favorite, 0 if not. */
int fav_toggle(int id){
    fav_load();
    if(id<=0)return 0;
    for(int i=0;i<g_count;i++)if(g_ids[i]==id){
        memmove(&g_ids[i],&g_ids[i+1],(size_t)(g_count-i-1)*sizeof(int));
        g_count--;fav_save();return 0;
    }
    if(g_count>=FAV_MAX)return 0;
    g_ids[g_count++]=id;fav_save();return 1;
}
