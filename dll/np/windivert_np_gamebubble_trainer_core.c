#define _POSIX_C_SOURCE 200809L
#include "windivert_np_gamebubble_trainer_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <math.h>

#define GBTR_MAGIC 0x52544247u
#define GBTR_FOOTER_MAGIC 0x46544247u
#define GBTR_HEADER_BYTES 32u
#define GBTR_RECORD_BYTES 20u
#define GBTR_FOOTER_BYTES 24u
#define GBTR_BLOCK_US 10000000ull
static const uint32_t edges[24]={50,75,100,150,200,300,400,600,800,1200,1600,2400,3200,4800,6400,9600,12800,19200,25600,38400,51200,76800,102400,153600};
static uint16_t rd16(const unsigned char*p){return (uint16_t)(p[0]|((uint16_t)p[1]<<8));}
static uint32_t rd32(const unsigned char*p){return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static uint64_t rd64(const unsigned char*p){return (uint64_t)rd32(p)|((uint64_t)rd32(p+4)<<32);}
uint32_t wdnp_gbt_size_bucket(uint32_t x){uint32_t b=0;while(x>1&&b<15){x>>=1;b++;}return b;}
uint32_t wdnp_gbt_gap_bucket(uint64_t x){unsigned i;for(i=0;i<24;i++)if(x<=edges[i])return i;return 23;}
uint32_t wdnp_gbt_child_get(const wdnp_gbt_node*n,uint16_t e){size_t l=0,h;if(!n||e>=384u)return 0;h=n->child_count;while(l<h){size_t m=l+(h-l)/2u;if(n->children[m].edge<e)l=m+1u;else h=m;}return l<n->child_count&&n->children[l].edge==e?n->children[l].node_index:0u;}
int wdnp_gbt_child_set(wdnp_gbt_node*n,uint16_t e,uint32_t v){size_t l=0,h,a,cap;wdnp_gbt_child*p;if(!n||e>=384u)return 0;h=n->child_count;while(l<h){size_t m=l+(h-l)/2u;if(n->children[m].edge<e)l=m+1u;else h=m;}a=l;if(a<n->child_count&&n->children[a].edge==e){if(v)n->children[a].node_index=v;else{memmove(&n->children[a],&n->children[a+1u],(n->child_count-a-1u)*sizeof(*n->children));--n->child_count;}return 1;}if(!v)return 1;if(n->child_count>=384u)return 0;if(n->child_count==n->child_capacity){cap=n->child_capacity?(size_t)n->child_capacity*2u:4u;if(cap>384u)cap=384u;p=(wdnp_gbt_child*)realloc(n->children,cap*sizeof(*p));if(!p)return 0;n->children=p;n->child_capacity=(uint16_t)cap;}memmove(&n->children[a+1u],&n->children[a],(n->child_count-a)*sizeof(*n->children));n->children[a].edge=e;n->children[a].reserved=0;n->children[a].node_index=v;++n->child_count;return 1;}
static void gbt_free_node_array(wdnp_gbt_node*n,size_t z){size_t i;if(!n)return;for(i=0;i<z;i++){free(n[i].children);free(n[i].gap_values);free(n[i].gap_counts);}free(n);}

static int gbt_iter_trace_ex(const char *path, wdnp_gbt_record **out,
                              size_t *count, int *recovered,
                              const wdnp_gbt_config *cfg)
{
    FILE *f;
    long file_size;
    unsigned char header[32], tail[24], chunk[4096u * 20u];
    uint64_t body, records = 0, base;
    int footer = 0;
    wdnp_gbt_record *items = NULL;

    if (!path || !out || !count) return 0;
    *out = NULL;
    *count = 0;
    if (recovered) *recovered = 0;
    f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) || (file_size = ftell(f)) < 32 ||
        fseek(f, 0, SEEK_SET) || fread(header, 1, 32, f) != 32)
        goto bad;
    if (rd32(header) != GBTR_MAGIC || rd16(header + 4) != 1 ||
        rd16(header + 6) != 32 || rd32(header + 8) != 20 ||
        rd32(header + 12) || rd64(header + 16) || rd64(header + 24))
        goto bad;

    body = (uint64_t)file_size - 32u;
    if (body >= 24u) {
        if (fseek(f, file_size - 24, SEEK_SET) ||
            fread(tail, 1, 24, f) != 24)
            goto bad;
        if (rd32(tail) == GBTR_FOOTER_MAGIC) {
            if (rd32(tail + 4) != 24u) goto bad;
            footer = 1;
            body -= 24u;
            if (body % 20u) goto bad;
            records = body / 20u;
            if (rd64(tail + 8) != records) goto bad;
            if (rd64(tail + 16) && recovered) *recovered = 1;
        }
    }
    if (!footer) {
        records = body / 20u;
        if (recovered) *recovered = 1;
    }
    /* Refuse oversized traces before allocating their record arrays. */
    if (records > WDNP_GBT_MAX_TOTAL_RECORDS ||
        records > SIZE_MAX / sizeof(*items))
        goto bad;
    items = (wdnp_gbt_record *)calloc((size_t)records, sizeof(*items));
    if (records && !items) goto bad;
    if (fseek(f, 32, SEEK_SET)) goto bad;

    /* Bounded 4096-record reads keep I/O scratch memory constant and make
       cancellation latency independent of total trace length. */
    for (base = 0; base < records; ) {
        size_t batch = (size_t)((records - base) > 4096u
                              ? 4096u : (records - base));
        size_t j;
        if (cfg && cfg->cancelled &&
            cfg->cancelled(cfg->cancel_context))
            goto bad;
        if (fread(chunk, 20u, batch, f) != batch) goto bad;
        for (j = 0; j < batch; ++j) {
            const unsigned char *raw = chunk + j * 20u;
            wdnp_gbt_record *item = &items[(size_t)base + j];
            item->timestamp_us = rd64(raw);
            item->flow_id = rd32(raw + 8);
            item->packet_size = rd32(raw + 12);
            item->direction = raw[16];
            item->protocol = raw[17];
            if (!item->timestamp_us || !item->packet_size ||
                item->direction > 1 || rd16(raw + 18))
                goto bad;
        }
        base += batch;
    }
    fclose(f);
    *out = items;
    *count = (size_t)records;
    return 1;

bad:
    free(items);
    fclose(f);
    return 0;
}
static int gbt_iter_trace_range(const char *path, wdnp_gbt_record **out,size_t *count,int *recovered,const wdnp_gbt_config *cfg,uint64_t offset,size_t limit,uint64_t *total_records){
 FILE *f;long file_size;unsigned char header[32],tail[24],chunk[4096u*20u];uint64_t body,records=0,base;size_t take;int footer=0;wdnp_gbt_record *items=NULL;
 if(!path||!out||!count||!limit)return 0;
 *out=NULL;*count=0;
 if(recovered)*recovered=0;
 f=fopen(path,"rb");
 if(!f)return 0;
 if(fseek(f,0,SEEK_END)||(file_size=ftell(f))<32||fseek(f,0,SEEK_SET)||fread(header,1,32,f)!=32)goto bad;
 if(rd32(header)!=GBTR_MAGIC||rd16(header+4)!=1||rd16(header+6)!=32||rd32(header+8)!=20||rd32(header+12)||rd64(header+16)||rd64(header+24))goto bad;
 body=(uint64_t)file_size-32u;if(body>=24u){if(fseek(f,file_size-24,SEEK_SET)||fread(tail,1,24,f)!=24)goto bad;if(rd32(tail)==GBTR_FOOTER_MAGIC){if(rd32(tail+4)!=24u)goto bad;footer=1;body-=24u;if(body%20u)goto bad;records=body/20u;if(rd64(tail+8)!=records)goto bad;if(rd64(tail+16)&&recovered)*recovered=1;}}
 if(!footer){records=body/20u;if(recovered)*recovered=1;}if(total_records)*total_records=records;if(offset>records)goto bad;
 take=(size_t)((records-offset)>(uint64_t)limit?limit:(records-offset));if(take>SIZE_MAX/sizeof(*items))goto bad;items=(wdnp_gbt_record*)calloc(take,sizeof(*items));if(take&&!items)goto bad;
 if(offset>(uint64_t)(LONG_MAX-32)/20u||fseek(f,(long)(32u+offset*20u),SEEK_SET))goto bad;
 for(base=0;base<take;){size_t batch=(take-(size_t)base)>4096u?4096u:take-(size_t)base,j;if(cfg&&cfg->cancelled&&cfg->cancelled(cfg->cancel_context))goto bad;if(fread(chunk,20u,batch,f)!=batch)goto bad;for(j=0;j<batch;j++){const unsigned char*raw=chunk+j*20u;wdnp_gbt_record*item=&items[(size_t)base+j];item->timestamp_us=rd64(raw);item->flow_id=rd32(raw+8);item->packet_size=rd32(raw+12);item->direction=raw[16];item->protocol=raw[17];if(!item->timestamp_us||!item->packet_size||item->direction>1||rd16(raw+18))goto bad;}base+=batch;}
 fclose(f);*out=items;*count=take;return 1;bad:free(items);fclose(f);return 0;
}
int wdnp_gbt_iter_trace(const char*path,wdnp_gbt_record**out,size_t*count,int*recovered){return gbt_iter_trace_ex(path,out,count,recovered,NULL);}
int wdnp_gbt_trace_drop_stats(const char*path,uint64_t*complete,uint64_t*dropped){FILE*f;long size;unsigned char tail[24];if(complete)*complete=0;if(dropped)*dropped=0;f=fopen(path,"rb");if(!f)return 0;if(fseek(f,0,SEEK_END)||(size=ftell(f))<56||fseek(f,-24,SEEK_END)||fread(tail,1,24,f)!=24){fclose(f);return 0;}fclose(f);if(rd32(tail)!=GBTR_FOOTER_MAGIC)return 0;if(complete)*complete=rd64(tail+8);if(dropped)*dropped=rd64(tail+16);return 1;}
static int cmp_record(const void*x,const void*y){const wdnp_gbt_record*a=x,*b=y;if(a->session_index!=b->session_index)return a->session_index<b->session_index?-1:1;if(a->flow_id!=b->flow_id)return a->flow_id<b->flow_id?-1:1;if(a->direction!=b->direction)return a->direction<b->direction?-1:1;if(a->protocol!=b->protocol)return a->protocol<b->protocol?-1:1;if(a->timestamp_us!=b->timestamp_us)return a->timestamp_us<b->timestamp_us?-1:1;return 0;}

static int stable_sort_records(wdnp_gbt_record *a,size_t n,const wdnp_gbt_config*cfg){
    wdnp_gbt_record *tmp; size_t width,left,mid,right,i,j,k,poll=0;
    if(n<2)return 1;
    tmp=(wdnp_gbt_record*)malloc(n*sizeof(*tmp)); if(!tmp)return 0;
    for(width=1;width<n;){
        for(left=0;left<n;left+=2*width){if(cfg&&cfg->cancelled&&cfg->cancelled(cfg->cancel_context)){free(tmp);return 0;}mid=left+width;if(mid>n)mid=n;right=mid+width;if(right>n)right=n;i=left;j=mid;k=left;
            while(i<mid&&j<right){if(((++poll)&4095u)==0&&cfg&&cfg->cancelled&&cfg->cancelled(cfg->cancel_context)){free(tmp);return 0;}tmp[k++]=cmp_record(&a[i],&a[j])<=0?a[i++]:a[j++];}
            while(i<mid)tmp[k++]=a[i++];
            while(j<right)tmp[k++]=a[j++];
        }
        memcpy(a,tmp,n*sizeof(*a));if(width>n/2)break;width*=2;
    }
    free(tmp);return 1;
}
static int node_key_equal(const wdnp_gbt_node*n,uint16_t root,const uint16_t*path,unsigned depth){return n->root_slot==root&&n->depth==depth&&(!depth||memcmp(n->edge,path,depth*sizeof(uint16_t))==0);}
static uint64_t node_hash(uint16_t root,const uint16_t*path,unsigned depth){uint64_t h=1469598103934665603ull;unsigned i;h=(h^root)*1099511628211ull;h=(h^depth)*1099511628211ull;for(i=0;i<depth;i++)h=(h^path[i])*1099511628211ull;return h;}
static int index_rebuild(wdnp_gbt_database*d,size_t capacity){size_t*slots=(size_t*)calloc(capacity,sizeof(size_t));size_t i;if(!slots)return 0;for(i=1;i<d->node_count;i++){wdnp_gbt_node*n=&d->nodes[i];size_t p=(size_t)node_hash(n->root_slot,n->edge,n->depth)&(capacity-1);while(slots[p])p=(p+1)&(capacity-1);slots[p]=i;}free(d->index_slots);d->index_slots=slots;d->index_capacity=capacity;d->index_tombstone_count=0;return 1;}
static size_t find_node(wdnp_gbt_database*d,uint16_t root,const uint16_t*path,unsigned depth,int create,uint8_t direction){
 size_t p,tomb=SIZE_MAX,probes=0;
 if(!d->index_capacity){
  if(!create){size_t i;for(i=1;i<d->node_count;i++)if(node_key_equal(&d->nodes[i],root,path,depth))return i;return 0;}
  if(!index_rebuild(d,512))return 0;
 }
 if(create&&(d->node_count+1)*10>d->index_capacity*7){
  if(d->index_capacity>SIZE_MAX/2||!index_rebuild(d,d->index_capacity*2))return 0;
 }
 p=(size_t)node_hash(root,path,depth)&(d->index_capacity-1);
 while(probes<d->index_capacity&&d->index_slots[p]){
  size_t i=d->index_slots[p];
  if(i==SIZE_MAX){if(tomb==SIZE_MAX)tomb=p;}
  else if(node_key_equal(&d->nodes[i],root,path,depth))return i;
  p=(p+1)&(d->index_capacity-1);probes++;
 }
 if(!create)return 0;
 if(tomb!=SIZE_MAX)p=tomb;
 else if(probes>=d->index_capacity)return 0;
 if(d->node_count==d->node_capacity){
  size_t nc=d->node_capacity?d->node_capacity*2:256;
  wdnp_gbt_node*q=(wdnp_gbt_node*)realloc(d->nodes,nc*sizeof(*q));
  if(!q)return 0;
  memset(q+d->node_capacity,0,(nc-d->node_capacity)*sizeof(*q));
  d->nodes=q;d->node_capacity=nc;
 }
 {
  size_t i=d->node_count++;
  if(d->index_slots[p]==SIZE_MAX&&d->index_tombstone_count)d->index_tombstone_count--;
  memset(&d->nodes[i],0,sizeof(d->nodes[i]));
  d->nodes[i].root_slot=root;d->nodes[i].depth=(uint8_t)depth;
  d->nodes[i].direction=direction;
  if(depth)memcpy(d->nodes[i].edge,path,depth*sizeof(uint16_t));
  d->index_slots[p]=i;return i;
 }
}
static void index_remove_node(wdnp_gbt_database*d,size_t idx){
 const wdnp_gbt_node*n=&d->nodes[idx];size_t p,probes=0;
 if(!d->index_capacity)return;
 p=(size_t)node_hash(n->root_slot,n->edge,n->depth)&(d->index_capacity-1);
 while(probes<d->index_capacity&&d->index_slots[p]){
  if(d->index_slots[p]==idx){d->index_slots[p]=SIZE_MAX;d->index_tombstone_count++;return;}
  p=(p+1)&(d->index_capacity-1);probes++;
 }
}
static int index_insert_existing(wdnp_gbt_database*d,size_t idx){
 const wdnp_gbt_node*n=&d->nodes[idx];size_t p,tomb=SIZE_MAX,probes=0;
 if(!d->index_capacity)return 0;
 p=(size_t)node_hash(n->root_slot,n->edge,n->depth)&(d->index_capacity-1);
 while(probes<d->index_capacity&&d->index_slots[p]){
  if(d->index_slots[p]==SIZE_MAX&&tomb==SIZE_MAX)tomb=p;
  p=(p+1)&(d->index_capacity-1);probes++;
 }
 if(tomb!=SIZE_MAX){p=tomb;if(d->index_tombstone_count)d->index_tombstone_count--;}
 else if(probes>=d->index_capacity)return 0;
 d->index_slots[p]=idx;return 1;
}
#define WDNP_GBT_BUILD_CANDIDATES_PER_DIRECTION 65536u
typedef struct { size_t *items[2]; size_t count[2]; size_t *position; } gbt_candidate_heap;
static int gbt_candidate_less(const wdnp_gbt_database*d,size_t a,size_t b){
 if(d->nodes[a].sample_count!=d->nodes[b].sample_count)return d->nodes[a].sample_count<d->nodes[b].sample_count;
 return a<b;
}
static void gbt_heap_swap(gbt_candidate_heap*h,unsigned dir,size_t a,size_t b){
 size_t x=h->items[dir][a],y=h->items[dir][b];h->items[dir][a]=y;h->items[dir][b]=x;h->position[x]=b;h->position[y]=a;
}
static void gbt_heap_down(const wdnp_gbt_database*d,gbt_candidate_heap*h,unsigned dir,size_t at){
 size_t n=h->count[dir];for(;;){size_t l=at*2+1,r=l+1,m=at;
 if(l<n&&gbt_candidate_less(d,h->items[dir][l],h->items[dir][m]))m=l;
 if(r<n&&gbt_candidate_less(d,h->items[dir][r],h->items[dir][m]))m=r;
 if(m==at)break;
 gbt_heap_swap(h,dir,at,m);at=m;}
}
static size_t gbt_candidate_touch(wdnp_gbt_database*d,gbt_candidate_heap*h,uint16_t root,const uint16_t*path,unsigned depth,uint8_t direction){
 size_t idx,pos;unsigned dir=direction?1u:0u;idx=find_node(d,root,path,depth,0,direction);
 if(idx){if(d->nodes[idx].sample_count==UINT64_MAX)return 0;d->nodes[idx].sample_count++;gbt_heap_down(d,h,dir,h->position[idx]);return idx;}
 if(h->count[dir]<WDNP_GBT_BUILD_CANDIDATES_PER_DIRECTION){
  idx=find_node(d,root,path,depth,1,direction);if(!idx)return 0;d->nodes[idx].sample_count=1;
  pos=h->count[dir]++;h->items[dir][pos]=idx;h->position[idx]=pos;
  while(pos){size_t parent=(pos-1)/2;if(!gbt_candidate_less(d,idx,h->items[dir][parent]))break;gbt_heap_swap(h,dir,pos,parent);pos=parent;}return idx;
 }
 idx=h->items[dir][0];{uint64_t floor_count=d->nodes[idx].sample_count;wdnp_gbt_node*n=&d->nodes[idx];
 index_remove_node(d,idx);free(n->gap_values);free(n->gap_counts);memset(n,0,sizeof(*n));n->root_slot=root;n->depth=(uint8_t)depth;n->direction=direction;
 if(depth)memcpy(n->edge,path,depth*sizeof(uint16_t));
 n->sample_count=floor_count+1u;}
 if(d->index_tombstone_count>d->index_capacity/4){if(!index_rebuild(d,d->index_capacity))return 0;}
 else if(!index_insert_existing(d,idx))return 0;
 gbt_heap_down(d,h,dir,0);return idx;
}
static int add_gap(wdnp_gbt_node*n,uint64_t gap,size_t*entry_budget){
 size_t i,best=0,reserve=WDNP_GBT_MAX_HISTOGRAM_ENTRIES/2u;
 uint64_t distance=UINT64_MAX,limit=WDNP_GBT_MAX_HISTOGRAM_ENTRIES>reserve?WDNP_GBT_MAX_HISTOGRAM_ENTRIES-reserve:0u;
 for(i=0;i<n->gap_len;i++)if(n->gap_values[i]==gap){n->gap_counts[i]++;n->sample_count++;return 1;}
 /* Preserve exact gaps until the global budget approaches its ceiling. Under
    pressure, quantize new samples to 64us and fold them into the nearest
    existing per-node bin. The reserved half-budget is ample for one initial bin per candidate. */
 if(entry_budget&&*entry_budget>=limit&&n->gap_len){
  uint64_t quantized=((gap+32u)/64u)*64u;if(!quantized)quantized=64u;
  for(i=0;i<n->gap_len;i++){uint64_t d=n->gap_values[i]>quantized?n->gap_values[i]-quantized:quantized-n->gap_values[i];if(d<distance){distance=d;best=i;}}
  n->gap_counts[best]++;n->sample_count++;return 1;
 }
 if(n->gap_len==n->gap_cap){size_t cap=n->gap_cap?n->gap_cap*2u:8u;uint64_t*v=(uint64_t*)realloc(n->gap_values,cap*sizeof(uint64_t));uint64_t*k;if(!v)return 0;
  n->gap_values=v;k=(uint64_t*)realloc(n->gap_counts,cap*sizeof(uint64_t));if(!k)return 0;n->gap_counts=k;n->gap_cap=cap;}
 n->gap_values[n->gap_len]=gap;n->gap_counts[n->gap_len]=1;n->gap_len++;if(entry_budget)(*entry_budget)++;
 n->sample_count++;
 return 1;
}
static uint64_t cluster_quantile(const wdnp_gbt_node*n,size_t begin,size_t end,uint64_t target){size_t i;uint64_t acc=0;for(i=begin;i<end;i++){acc+=n->gap_counts[i];if(acc>=target)return n->gap_values[i];}return 0;}
static void cluster_stats(const wdnp_gbt_node*n,size_t begin,size_t end,uint64_t weight,uint64_t*p10,uint64_t*p50,uint64_t*p90,int*stable,uint32_t maxcv){*p10=cluster_quantile(n,begin,end,(weight+9)/10);*p50=cluster_quantile(n,begin,end,(weight+1)/2);*p90=cluster_quantile(n,begin,end,(weight*9+9)/10);*stable=*p50&&((*p90-*p10)*1000ull<=((uint64_t)maxcv*(*p50)));}
static int summarize(wdnp_gbt_node*n,uint32_t maxcv){size_t i,j,split=0;uint64_t total=0,left_count,right_count,secondary_count;double best=HUGE_VAL,best_left=0,best_right=0,*sum=NULL,*square=NULL;uint64_t*weight=NULL;int stable=0;for(i=0;i<n->gap_len;i++)total+=n->gap_counts[i];for(i=0;i<n->gap_len;i++){size_t b=i;for(j=i+1;j<n->gap_len;j++)if(n->gap_values[j]<n->gap_values[b])b=j;if(b!=i){uint64_t v=n->gap_values[i],c=n->gap_counts[i];n->gap_values[i]=n->gap_values[b];n->gap_counts[i]=n->gap_counts[b];n->gap_values[b]=v;n->gap_counts[b]=c;}}
if(n->gap_len>=2){sum=(double*)calloc(n->gap_len+1,sizeof(double));square=(double*)calloc(n->gap_len+1,sizeof(double));weight=(uint64_t*)calloc(n->gap_len+1,sizeof(uint64_t));if(!sum||!square||!weight){free(sum);free(square);free(weight);return -1;}for(i=0;i<n->gap_len;i++){double l=log((double)n->gap_values[i]);weight[i+1]=weight[i]+n->gap_counts[i];sum[i+1]=sum[i]+l*n->gap_counts[i];square[i+1]=square[i]+l*l*n->gap_counts[i];}for(i=1;i<n->gap_len;i++){uint64_t lc=weight[i],rc=total-lc;double ls=sum[i],rs=sum[n->gap_len]-ls,lc_log,rc_log,cost;if(lc*4<total||rc*4<total)continue;lc_log=ls/(double)lc;rc_log=rs/(double)rc;if(rc_log-lc_log<=log(1.30))continue;cost=(square[i]-ls*ls/(double)lc)+((square[n->gap_len]-square[i])-rs*rs/(double)rc);if(cost<best){best=cost;split=i;best_left=lc_log;best_right=rc_log;}}free(sum);free(square);free(weight);}
if(split){left_count=0;for(i=0;i<split;i++)left_count+=n->gap_counts[i];right_count=total-left_count;if(left_count>=right_count){cluster_stats(n,0,split,left_count,&n->p10,&n->p50,&n->p90,&stable,maxcv);secondary_count=right_count;n->mode2_us=(uint64_t)floor(exp(best_right)+0.5);}else{cluster_stats(n,split,n->gap_len,right_count,&n->p10,&n->p50,&n->p90,&stable,maxcv);secondary_count=left_count;n->mode2_us=(uint64_t)floor(exp(best_left)+0.5);}n->mode2_permille=(uint32_t)((secondary_count*1000+total/2)/total);{uint64_t a,b,c;int secondary_stable;if(left_count>=right_count)cluster_stats(n,split,n->gap_len,right_count,&a,&b,&c,&secondary_stable,maxcv);else cluster_stats(n,0,split,left_count,&a,&b,&c,&secondary_stable,maxcv);return stable&&secondary_stable;}}
cluster_stats(n,0,n->gap_len,total,&n->p10,&n->p50,&n->p90,&stable,maxcv);return stable;}
static int path_tuple_compare(const uint16_t*a,const uint16_t*b,unsigned depth){unsigned i;for(i=0;i<depth;i++)if(a[i]!=b[i])return a[i]<b[i]?-1:1;return 0;}
static int node_rank_before(const wdnp_gbt_node*a,const wdnp_gbt_node*b){if(a->sample_count!=b->sample_count)return a->sample_count>b->sample_count;if(a->depth!=b->depth)return a->depth<b->depth;if(a->root_slot!=b->root_slot)return a->root_slot<b->root_slot;for(unsigned i=0;i<a->depth;i++)if(a->edge[i]!=b->edge[i])return a->edge[i]<b->edge[i];return 0;}
static int key_order(const void*aa,const void*bb,void*ctx){wdnp_gbt_database*d=ctx;size_t a=*(const size_t*)aa,b=*(const size_t*)bb;wdnp_gbt_node*x=&d->nodes[a],*y=&d->nodes[b];if(x->depth!=y->depth)return x->depth<y->depth?-1:1;if(x->root_slot!=y->root_slot)return x->root_slot<y->root_slot?-1:1;return path_tuple_compare(x->edge,y->edge,x->depth);}
/* Portable stable merge sort avoids qsort_r ABI differences and quadratic ranking. */
static int sort_indices(size_t*v,size_t n,wdnp_gbt_database*d,int rank){size_t width,left,mid,right,i,j,k;size_t*tmp;if(n<2)return 1;tmp=(size_t*)malloc(n*sizeof(size_t));if(!tmp)return 0;for(width=1;width<n;){for(left=0;left<n;left+=2*width){mid=left+width;if(mid>n)mid=n;right=mid+width;if(right>n)right=n;i=left;j=mid;k=left;while(i<mid&&j<right){int cmp;if(rank){wdnp_gbt_node*a=&d->nodes[v[i]],*b=&d->nodes[v[j]];cmp=node_rank_before(a,b)?-1:(node_rank_before(b,a)?1:0);}else cmp=key_order(&v[i],&v[j],d);tmp[k++]=cmp<=0?v[i++]:v[j++];}while(i<mid)tmp[k++]=v[i++];while(j<right)tmp[k++]=v[j++];}memcpy(v,tmp,n*sizeof(size_t));if(width>n/2)break;width*=2;}free(tmp);return 1;}
static size_t find_compact_node(const wdnp_gbt_node *nodes,size_t count,uint16_t root,const uint16_t *path,unsigned depth){size_t i;for(i=1;i<count;i++)if(node_key_equal(&nodes[i],root,path,depth))return i;return 0;}
static int gbt_populate_trace_hashes(wdnp_gbt_database*d,const char*const*paths,size_t count);
static int gbt_hashes_disjoint(const wdnp_gbt_database*a,const wdnp_gbt_database*b);
static int gbt_has_exact_histogram(const wdnp_gbt_database*d);
int wdnp_gbt_build_database(const char*const*paths,size_t pc,const wdnp_gbt_config*c,wdnp_gbt_database*out){size_t p,i,j,k;uint64_t burst_serial=0;size_t *order=NULL,*selected=NULL,selected_n=0;unsigned char*keep=NULL;uint32_t blocks=0;size_t histogram_entries=0;gbt_candidate_heap heap;memset(&heap,0,sizeof(heap));if(!paths||!pc||pc>UINT32_MAX||!c||!out||c->gap_split_us<1000||c->gap_split_us>20000000||!c->min_bursts||!c->min_sessions||c->max_cv_permille<1||c->max_cv_permille>1000)return 0;memset(out,0,sizeof(*out));out->gap_split_us=c->gap_split_us;out->min_bursts=c->min_bursts;out->min_sessions=c->min_sessions;out->max_cv_permille=c->max_cv_permille;out->roots=(uint32_t*)calloc(WDNP_GBT_ROOT_COUNT,sizeof(uint32_t));out->nodes=(wdnp_gbt_node*)calloc(2u*WDNP_GBT_BUILD_CANDIDATES_PER_DIRECTION+1u,sizeof(wdnp_gbt_node));heap.items[0]=(size_t*)malloc(WDNP_GBT_BUILD_CANDIDATES_PER_DIRECTION*sizeof(size_t));heap.items[1]=(size_t*)malloc(WDNP_GBT_BUILD_CANDIDATES_PER_DIRECTION*sizeof(size_t));heap.position=(size_t*)malloc((2u*WDNP_GBT_BUILD_CANDIDATES_PER_DIRECTION+1u)*sizeof(size_t));if(!out->roots||!out->nodes||!heap.items[0]||!heap.items[1]||!heap.position)goto fail;for(i=0;i<2u*WDNP_GBT_BUILD_CANDIDATES_PER_DIRECTION+1u;i++)heap.position[i]=SIZE_MAX;out->node_capacity=2u*WDNP_GBT_BUILD_CANDIDATES_PER_DIRECTION+1u;out->node_count=1;
for(p=0;p<pc;p++){uint64_t complete=0,dropped=0,total_records=0,offset;
 if(wdnp_gbt_trace_drop_stats(paths[p],&complete,&dropped)){uint64_t rt;if(dropped>UINT64_MAX-complete)goto fail;rt=complete+dropped;if(rt&&dropped>rt/100)goto fail;}
 {wdnp_gbt_record*probe=NULL;size_t pn=0;if(!gbt_iter_trace_range(paths[p],&probe,&pn,NULL,c,0,1,&total_records))goto fail;free(probe);}
 for(offset=0;offset<total_records;offset+=WDNP_GBT_MAX_TOTAL_RECORDS){wdnp_gbt_record*r=NULL;size_t n=0;if(!gbt_iter_trace_range(paths[p],&r,&n,NULL,c,offset,WDNP_GBT_MAX_TOTAL_RECORDS,NULL))goto fail;for(size_t z=0;z<n;z++)r[z].session_index=(uint32_t)(p+1);if(!stable_sort_records(r,n,c)){free(r);goto fail;}i=0;
  while(i<n){if(c->cancelled&&c->cancelled(c->cancel_context)){free(r);goto fail;}size_t ge=i+1;while(ge<n&&r[ge].flow_id==r[i].flow_id&&r[ge].direction==r[i].direction&&r[ge].protocol==r[i].protocol)ge++;size_t seg=i;
   while(seg<ge){size_t e=seg+1;while(e<ge&&r[e].timestamp_us>r[e-1].timestamp_us&&r[e].timestamp_us-r[e-1].timestamp_us<=c->gap_split_us)e++;
    if(e-seg>=2){uint64_t first_ts=r[seg].timestamp_us,lastblock=UINT64_MAX;for(j=seg;j+1<e;j++){uint64_t bi=(r[j].timestamp_us-first_ts)/GBTR_BLOCK_US;if(bi!=lastblock){blocks++;lastblock=bi;}}
     for(j=seg;j+1<e;j++){if((j&4095u)==0&&c->cancelled&&c->cancelled(c->cancel_context)){free(r);goto fail;}uint16_t path[8];unsigned depth;uint32_t root=((uint32_t)r[j].direction*256u+r[j].protocol)*16u+wdnp_gbt_size_bucket(r[j].packet_size);uint16_t root16=(uint16_t)root;uint64_t gap=r[j+1].timestamp_us-r[j].timestamp_us;if(!gap||gap>c->gap_split_us)break;
      for(depth=0;depth<8&&j+depth+1<e;depth++){size_t ni;uint64_t g=r[j+depth+1].timestamp_us-r[j+depth].timestamp_us;if(!g||g>c->gap_split_us)break;ni=gbt_candidate_touch(out,&heap,root16,path,depth,r[j].direction);if(!ni){free(r);goto fail;}if(depth==7)break;path[depth]=(uint16_t)(wdnp_gbt_gap_bucket(g)*16u+wdnp_gbt_size_bucket(r[j+depth+1].packet_size));}
     }
    }seg=e;
   }i=ge;
  }free(r);
 }
}
/* Remove candidates with missing ancestors before the exact-statistics pass,
   matching the Python bounded-candidate builder. Process parents first. */
for(unsigned depth=1;depth<=WDNP_GBT_MAX_DEPTH;depth++){
 for(i=1;i<out->node_count;i++){
  wdnp_gbt_node*n=&out->nodes[i];
  if(n->depth!=depth||!n->sample_count)continue;
  if((i&4095u)==0&&c->cancelled&&c->cancelled(c->cancel_context))goto fail;
  if(!find_node(out,n->root_slot,n->edge,n->depth-1,0,n->direction)){
   index_remove_node(out,i);
   n->sample_count=0;
  }
 }
}
/* Each bounded trace chunk is released before the next pass. */for(i=1;i<out->node_count;i++)out->nodes[i].sample_count=0;
/* Second pass counts one support per (burst, ten-second block) and one per session. */
burst_serial=0;
for(p=0;p<pc;p++){uint64_t total_records=0,offset;{wdnp_gbt_record*probe=NULL;size_t pn=0;if(!gbt_iter_trace_range(paths[p],&probe,&pn,NULL,c,0,1,&total_records))goto fail;free(probe);}
 for(offset=0;offset<total_records;offset+=WDNP_GBT_MAX_TOTAL_RECORDS){wdnp_gbt_record*r=NULL;size_t n=0;if(c->cancelled&&c->cancelled(c->cancel_context))goto fail;if(!gbt_iter_trace_range(paths[p],&r,&n,NULL,c,offset,WDNP_GBT_MAX_TOTAL_RECORDS,NULL))goto fail;for(size_t z=0;z<n;z++)r[z].session_index=(uint32_t)(p+1);if(!stable_sort_records(r,n,c)){free(r);goto fail;}i=0;
  while(i<n){size_t ge=i+1;while(ge<n&&r[ge].flow_id==r[i].flow_id&&r[ge].direction==r[i].direction&&r[ge].protocol==r[i].protocol)ge++;size_t seg=i;
   while(seg<ge){size_t e=seg+1;while(e<ge&&r[e].timestamp_us>r[e-1].timestamp_us&&r[e].timestamp_us-r[e-1].timestamp_us<=c->gap_split_us)e++;
    if(e-seg>=2){uint64_t first_ts=r[seg].timestamp_us,burst_id=++burst_serial;
     for(j=seg;j+1<e;j++){if((j&4095u)==0&&c->cancelled&&c->cancelled(c->cancel_context)){free(r);goto fail;}uint16_t path[8];unsigned d;uint16_t root=(uint16_t)(((uint32_t)r[j].direction*256u+r[j].protocol)*16u+wdnp_gbt_size_bucket(r[j].packet_size));
      for(d=0;d<8&&j+d+1<e;d++){uint64_t gap=r[j+d+1].timestamp_us-r[j+d].timestamp_us;size_t ni;if(!gap||gap>c->gap_split_us)break;ni=find_node(out,root,path,d,0,r[j].direction);
       if(ni){wdnp_gbt_node*nd=&out->nodes[ni];if(!add_gap(nd,gap,&histogram_entries)){free(r);goto fail;}{uint64_t block=(r[j+d].timestamp_us-first_ts)/GBTR_BLOCK_US;if(nd->last_burst_id!=burst_id||nd->last_block_index!=block){nd->bursts++;nd->last_burst_id=burst_id;nd->last_block_index=block;}}if(nd->last_session!=(uint32_t)(p+1)){nd->sessions++;nd->last_session=(uint32_t)(p+1);}}
       if(d==7)break;
       path[d]=(uint16_t)(wdnp_gbt_gap_bucket(gap)*16u+wdnp_gbt_size_bucket(r[j+d+1].packet_size));
      }
     }
    }seg=e;
   }i=ge;
  }free(r);
 }
}
/* Prune to the strongest 4096 nodes per direction while preserving parents. */
keep=(unsigned char*)calloc(out->node_count,1);if(!keep)goto fail;for(unsigned dir=0;dir<2;dir++){size_t cnt=0;for(i=1;i<out->node_count;i++)if(out->nodes[i].direction==dir&&out->nodes[i].sample_count)cnt++;order=(size_t*)malloc(cnt*sizeof(size_t));if(cnt&&!order)goto fail;k=0;for(i=1;i<out->node_count;i++)if(out->nodes[i].direction==dir&&out->nodes[i].sample_count)order[k++]=i;if(!sort_indices(order,cnt,out,1))goto fail;if(cnt>WDNP_GBT_MAX_NODES_PER_DIRECTION)cnt=WDNP_GBT_MAX_NODES_PER_DIRECTION;for(i=0;i<cnt;i++)keep[order[i]]=1;free(order);order=NULL;}
for(unsigned depth=1;depth<=WDNP_GBT_MAX_DEPTH;depth++)for(i=1;i<out->node_count;i++)if(keep[i]&&out->nodes[i].depth==depth){wdnp_gbt_node*n=&out->nodes[i];size_t parent=find_node(out,n->root_slot,n->edge,n->depth-1,0,n->direction);if(!parent||!keep[parent])keep[i]=0;}
for(i=1;i<out->node_count;i++)if(keep[i])selected_n++;
selected=(size_t*)malloc(selected_n*sizeof(size_t));if(selected_n&&!selected)goto fail;k=0;for(i=1;i<out->node_count;i++)if(keep[i])selected[k++]=i;if(!sort_indices(selected,selected_n,out,0))goto fail;
{size_t new_capacity=selected_n?selected_n+1:2;wdnp_gbt_node*newnodes=(wdnp_gbt_node*)calloc(new_capacity,sizeof(*newnodes));uint32_t*newroots=(uint32_t*)calloc(WDNP_GBT_ROOT_COUNT,sizeof(uint32_t));if(!newnodes||!newroots){gbt_free_node_array(newnodes,new_capacity);free(newroots);goto fail;}for(i=0;i<selected_n;i++){wdnp_gbt_node*src=&out->nodes[selected[i]],*dst=&newnodes[i+1];*dst=*src;dst->gap_values=NULL;dst->gap_counts=NULL;dst->gap_cap=dst->gap_len=0;dst->last_burst_id=0;dst->last_block_index=0;dst->last_session=0;dst->suffix_link=0;dst->children=NULL;dst->child_count=dst->child_capacity=0;if(src->gap_len){dst->gap_values=(uint64_t*)malloc(src->gap_len*sizeof(uint64_t));dst->gap_counts=(uint64_t*)malloc(src->gap_len*sizeof(uint64_t));if(!dst->gap_values||!dst->gap_counts){gbt_free_node_array(newnodes,new_capacity);free(newroots);goto fail;}memcpy(dst->gap_values,src->gap_values,src->gap_len*sizeof(uint64_t));memcpy(dst->gap_counts,src->gap_counts,src->gap_len*sizeof(uint64_t));dst->gap_len=dst->gap_cap=src->gap_len;}int stable=summarize(dst,c->max_cv_permille);if(stable<0){gbt_free_node_array(newnodes,new_capacity);free(newroots);goto fail;}if(dst->direction)dst->flags|=WDNP_GBT_FLAG_DIRECTION_IN;if(dst->bursts>=c->min_bursts&&dst->sessions>=c->min_sessions&&stable)dst->flags|=WDNP_GBT_FLAG_ELIGIBLE;else dst->flags&=~WDNP_GBT_FLAG_ELIGIBLE;if(!dst->depth)newroots[dst->root_slot]=(uint32_t)(i+1);}
/* Rebuild trie children and suffix links after stable node reindexing. */
for(i=1;i<=selected_n;i++){wdnp_gbt_node*dst=&newnodes[i];if(!dst->depth){dst->suffix_link=0;continue;}size_t parent=find_compact_node(newnodes,i,dst->root_slot,dst->edge,dst->depth-1);if(!parent){gbt_free_node_array(newnodes,new_capacity);free(newroots);goto fail;}if(!wdnp_gbt_child_set(&newnodes[parent],dst->edge[dst->depth-1],(uint32_t)i))goto fail;{uint16_t suffix_root=(uint16_t)(dst->root_slot-(dst->root_slot%WDNP_GBT_SIZE_BUCKETS)+(dst->edge[0]%WDNP_GBT_SIZE_BUCKETS));size_t suffix=find_compact_node(newnodes,i,suffix_root,dst->edge+1,dst->depth-1);if(!suffix){gbt_free_node_array(newnodes,new_capacity);free(newroots);goto fail;}dst->suffix_link=(uint32_t)suffix;}}
for(i=0;i<out->node_count;i++){free(out->nodes[i].gap_values);free(out->nodes[i].gap_counts);}free(out->nodes);free(out->roots);out->nodes=newnodes;out->roots=newroots;out->node_count=selected_n?selected_n+1:2;out->node_capacity=out->node_count;free(out->index_slots);out->index_slots=NULL;out->index_capacity=0;}
out->training_block_count=blocks;if(!gbt_populate_trace_hashes(out,paths,pc))goto fail;free(keep);free(selected);free(heap.items[0]);free(heap.items[1]);free(heap.position);return 1;
fail:free(order);free(selected);free(keep);free(heap.items[0]);free(heap.items[1]);free(heap.position);wdnp_gbt_free_database(out);return 0;}
void wdnp_gbt_free_database(wdnp_gbt_database*d){size_t i;if(!d)return;for(i=0;i<d->node_count;i++){free(d->nodes?d->nodes[i].children:NULL);free(d->nodes?d->nodes[i].gap_values:NULL);free(d->nodes?d->nodes[i].gap_counts:NULL);}free(d->nodes);free(d->roots);free(d->index_slots);free(d->raw_records);free(d->processed_trace_hashes);memset(d,0,sizeof(*d));}


typedef struct { const wdnp_gbt_database *old_db, *new_db; wdnp_gbt_database *out; uint32_t decay; wdnp_gbt_cancel_fn cancelled; void *cancel_context; } gbt_merge_ctx;
static uint64_t gbt_decay_support(uint64_t value,uint32_t decay){if(!value||!decay)return 0;{uint64_t v=value*decay/1000u;return v?v:1u;}}
static int gbt_add_count(wdnp_gbt_node*n,uint64_t gap,uint64_t count){size_t i;if(!count)return 1;for(i=0;i<n->gap_len;i++)if(n->gap_values[i]==gap){if(UINT64_MAX-n->gap_counts[i]<count||UINT64_MAX-n->sample_count<count)return 0;n->gap_counts[i]+=count;n->sample_count+=count;return 1;}if(n->gap_len==n->gap_cap){size_t c=n->gap_cap?n->gap_cap*2:8;uint64_t*v,*k;if(c<n->gap_cap||c>SIZE_MAX/sizeof(uint64_t))return 0;v=(uint64_t*)realloc(n->gap_values,c*sizeof(uint64_t));if(!v)return 0;n->gap_values=v;k=(uint64_t*)realloc(n->gap_counts,c*sizeof(uint64_t));if(!k)return 0;n->gap_counts=k;n->gap_cap=c;}n->gap_values[n->gap_len]=gap;n->gap_counts[n->gap_len]=count;n->gap_len++;if(UINT64_MAX-n->sample_count<count)return 0;n->sample_count+=count;return 1;}
static size_t gbt_merge_node(gbt_merge_ctx*c,size_t oi,size_t ni){
 const wdnp_gbt_node*o=oi?&c->old_db->nodes[oi]:NULL,*n=ni?&c->new_db->nodes[ni]:NULL;
 const wdnp_gbt_node*t=o?o:n;wdnp_gbt_node*d;size_t idx,j,oc[384],nc[384];uint64_t old_samples=0,ob=0,os=0;uint32_t active=0;
 if(c->cancelled&&c->cancelled(c->cancel_context))return 0;
 if(!t)return 0;
 if(c->out->node_count>=2u*WDNP_GBT_MAX_NODES_PER_DIRECTION*4u+1u)return 0;
 if(c->out->node_count==c->out->node_capacity){size_t cap=c->out->node_capacity?c->out->node_capacity*2:256;wdnp_gbt_node*p;if(cap>2u*WDNP_GBT_MAX_NODES_PER_DIRECTION*4u+1u)cap=2u*WDNP_GBT_MAX_NODES_PER_DIRECTION*4u+1u;p=(wdnp_gbt_node*)realloc(c->out->nodes,cap*sizeof(*p));if(!p)return 0;memset(p+c->out->node_capacity,0,(cap-c->out->node_capacity)*sizeof(*p));c->out->nodes=p;c->out->node_capacity=cap;}
 idx=c->out->node_count++;d=&c->out->nodes[idx];memset(d,0,sizeof(*d));d->root_slot=t->root_slot;d->depth=t->depth;d->direction=t->direction;if(t->depth)memcpy(d->edge,t->edge,t->depth*sizeof(uint16_t));
 if(o){for(j=0;j<o->gap_len;j++){if((j&4095u)==0&&c->cancelled&&c->cancelled(c->cancel_context))return 0;uint64_t v=o->gap_counts[j]*c->decay/1000u;if(v&&!gbt_add_count(d,o->gap_values[j],v))return 0;}old_samples=d->sample_count;if(old_samples)active|=o->flags&(0xFu<<8);ob=gbt_decay_support(o->bursts,c->decay);os=gbt_decay_support(o->sessions,c->decay);}
 if(n){for(j=0;j<n->gap_len;j++){if((j&4095u)==0&&c->cancelled&&c->cancelled(c->cancel_context))return 0;if(!gbt_add_count(d,n->gap_values[j],n->gap_counts[j]))return 0;}active|=n->flags&(0xFu<<8);}
 d->bursts=ob+(n?n->bursts:0);if(d->bursts>d->sample_count)d->bursts=d->sample_count;
 d->sessions=os+(n?n->sessions:0);if(d->sessions>d->bursts)d->sessions=d->bursts;
 d->flags=t->flags&WDNP_GBT_FLAG_DIRECTION_IN;
 if(d->sample_count){int stable=summarize(d,c->out->max_cv_permille);if(stable<0)return 0;if(d->bursts>=c->out->min_bursts&&d->sessions>=c->out->min_sessions&&stable)d->flags|=WDNP_GBT_FLAG_ELIGIBLE|active;}
 for(j=0;j<384;j++){oc[j]=o?wdnp_gbt_child_get(o,(uint16_t)j):0;nc[j]=n?wdnp_gbt_child_get(n,(uint16_t)j):0;}
 if(!d->depth)c->out->roots[d->root_slot]=(uint32_t)idx;
 for(j=0;j<384;j++){if((j&31u)==0&&c->cancelled&&c->cancelled(c->cancel_context))return 0;size_t child=gbt_merge_node(c,oc[j],nc[j]);if((oc[j]||nc[j])&&!child)return 0;d=&c->out->nodes[idx];if(child&&!wdnp_gbt_child_set(d,(uint16_t)j,(uint32_t)child))return 0;}
 return idx;
}

static int gbt_prune_merged(wdnp_gbt_database *db,wdnp_gbt_cancel_fn cancelled,void*cancel_context)
{
 size_t i,k,n=0,*order=NULL,*selected=NULL;unsigned char *keep=NULL;
 wdnp_gbt_node *newnodes=NULL;uint32_t *newroots=NULL;
 keep=(unsigned char*)calloc(db->node_count,1);if(!keep)return 0;
 for(unsigned dir=0;dir<2;dir++){
  if(cancelled&&cancelled(cancel_context))goto fail;
  size_t count=0;
  for(i=1;i<db->node_count;i++)if(db->nodes[i].direction==dir&&db->nodes[i].sample_count)count++;
  order=(size_t*)malloc((count?count:1)*sizeof(size_t));if(!order)goto fail;
  k=0;for(i=1;i<db->node_count;i++)if(db->nodes[i].direction==dir&&db->nodes[i].sample_count)order[k++]=i;
  if(!sort_indices(order,count,db,1))goto fail;
  if(count>WDNP_GBT_MAX_NODES_PER_DIRECTION)count=WDNP_GBT_MAX_NODES_PER_DIRECTION;
  for(i=0;i<count;i++)keep[order[i]]=1;
  free(order);order=NULL;
 }
 /* A kept node needs both its parent and its suffix node (GBPM requires a
  * suffix link below the root). Both are one level shallower, so deciding by
  * increasing depth closes the set in a single pass. */
 for(unsigned depth=1;depth<=WDNP_GBT_MAX_DEPTH;depth++)for(i=1;i<db->node_count;i++){
  if((i&1023u)==0&&cancelled&&cancelled(cancel_context))goto fail;
  if(!keep[i]||db->nodes[i].depth!=depth)continue;
  wdnp_gbt_node *node=&db->nodes[i];
  size_t parent=find_node(db,node->root_slot,node->edge,depth-1,0,node->direction);
  uint16_t suffix_root=(uint16_t)(node->root_slot-(node->root_slot%WDNP_GBT_SIZE_BUCKETS)+(node->edge[0]%WDNP_GBT_SIZE_BUCKETS));
  size_t suffix=find_node(db,suffix_root,node->edge+1,depth-1,0,node->direction);
  if(!parent||!keep[parent]||!suffix||!keep[suffix])keep[i]=0;
 }
 for(i=1;i<db->node_count;i++)if(keep[i])n++;
 selected=(size_t*)malloc((n?n:1)*sizeof(size_t));if(!selected)goto fail;
 k=0;for(i=1;i<db->node_count;i++)if(keep[i])selected[k++]=i;
 if(!sort_indices(selected,n,db,0))goto fail;
 newnodes=(wdnp_gbt_node*)calloc(n+1u,sizeof(*newnodes));
 newroots=(uint32_t*)calloc(WDNP_GBT_ROOT_COUNT,sizeof(uint32_t));
 if(!newnodes||!newroots)goto fail;
 for(i=0;i<n;i++){
  wdnp_gbt_node *src=&db->nodes[selected[i]],*dst=&newnodes[i+1];
  *dst=*src;dst->gap_values=NULL;dst->gap_counts=NULL;dst->gap_cap=dst->gap_len=0;
  dst->last_burst_id=0;dst->last_block_index=0;dst->last_session=0;
  dst->suffix_link=0;dst->children=NULL;dst->child_count=dst->child_capacity=0;
  if(src->gap_len){
   dst->gap_values=(uint64_t*)malloc(src->gap_len*sizeof(uint64_t));
   dst->gap_counts=(uint64_t*)malloc(src->gap_len*sizeof(uint64_t));
   if(!dst->gap_values||!dst->gap_counts)goto fail;
   memcpy(dst->gap_values,src->gap_values,src->gap_len*sizeof(uint64_t));
   memcpy(dst->gap_counts,src->gap_counts,src->gap_len*sizeof(uint64_t));
   dst->gap_len=dst->gap_cap=src->gap_len;
  }
  if(!dst->depth)newroots[dst->root_slot]=(uint32_t)(i+1);
 }
 for(i=1;i<=n;i++){
  wdnp_gbt_node *dst=&newnodes[i];
  if(!dst->depth)continue;
  {
   size_t parent=find_compact_node(newnodes,i,dst->root_slot,dst->edge,dst->depth-1);
   uint16_t sr=(uint16_t)(dst->root_slot-(dst->root_slot%WDNP_GBT_SIZE_BUCKETS)+(dst->edge[0]%WDNP_GBT_SIZE_BUCKETS));
   size_t suffix=find_compact_node(newnodes,i,sr,dst->edge+1,dst->depth-1);
   if(!parent||!suffix)goto fail;
   if(!wdnp_gbt_child_set(&newnodes[parent],dst->edge[dst->depth-1],(uint32_t)i))goto fail;
   dst->suffix_link=(uint32_t)suffix;
  }
 }
 gbt_free_node_array(db->nodes,db->node_count);
 free(db->roots);free(db->index_slots);
 db->nodes=newnodes;db->roots=newroots;db->node_count=db->node_capacity=n+1u;
 db->index_slots=NULL;db->index_capacity=0;
 free(keep);free(selected);return 1;
fail:
 if(newnodes)gbt_free_node_array(newnodes,n+1u);
 free(newroots);free(order);free(selected);free(keep);return 0;
}

int wdnp_gbt_merge_databases_ex(const wdnp_gbt_database*old_db,const wdnp_gbt_database*new_db,uint32_t decay,wdnp_gbt_cancel_fn cancelled,void*cancel_context,wdnp_gbt_database*out){
 gbt_merge_ctx c;size_t slot,hist_budget=0,hi;if(!old_db||!new_db||!out||!gbt_hashes_disjoint(old_db,new_db)||!gbt_has_exact_histogram(old_db)||!gbt_has_exact_histogram(new_db)||old_db->training_session_count>UINT32_MAX-new_db->training_session_count||decay>1000u||old_db->gap_split_us!=new_db->gap_split_us||old_db->min_bursts!=new_db->min_bursts||old_db->min_sessions!=new_db->min_sessions||old_db->max_cv_permille!=new_db->max_cv_permille)return 0;
 for(hi=1;hi<old_db->node_count;hi++){if(old_db->nodes[hi].gap_len>WDNP_GBT_MAX_HISTOGRAM_ENTRIES-hist_budget)return 0;hist_budget+=old_db->nodes[hi].gap_len;}for(hi=1;hi<new_db->node_count;hi++){if(new_db->nodes[hi].gap_len>WDNP_GBT_MAX_HISTOGRAM_ENTRIES-hist_budget)return 0;hist_budget+=new_db->nodes[hi].gap_len;}
 memset(out,0,sizeof(*out));out->gap_split_us=old_db->gap_split_us;out->min_bursts=old_db->min_bursts;out->min_sessions=old_db->min_sessions;out->max_cv_permille=old_db->max_cv_permille;
 out->roots=(uint32_t*)calloc(WDNP_GBT_ROOT_COUNT,sizeof(uint32_t));out->nodes=(wdnp_gbt_node*)calloc(256,sizeof(wdnp_gbt_node));if(!out->roots||!out->nodes)goto fail;out->node_capacity=256;out->node_count=1;c.old_db=old_db;c.new_db=new_db;c.out=out;c.decay=decay;c.cancelled=cancelled;c.cancel_context=cancel_context;
 for(slot=0;slot<WDNP_GBT_ROOT_COUNT;slot++){if(cancelled&&cancelled(cancel_context))goto fail;size_t x=gbt_merge_node(&c,old_db->roots[slot],new_db->roots[slot]);if((old_db->roots[slot]||new_db->roots[slot])&&!x)goto fail;out->roots[slot]=(uint32_t)x;}
 /* gbt_prune_merged performs the canonical depth/key reindex and rebuilds
  * every child and suffix link.  Do not build suffix links against the
  * temporary DFS order produced by gbt_merge_node. */
 /* Python merge_database drops this diagnostic-only build counter. */
 out->training_block_count=0;
 out->training_session_count=old_db->training_session_count+new_db->training_session_count;
 out->processed_trace_hash_count=old_db->processed_trace_hash_count+new_db->processed_trace_hash_count;
 out->processed_trace_hashes=(uint8_t*)malloc(out->processed_trace_hash_count*32u);if(!out->processed_trace_hashes)goto fail;
 memcpy(out->processed_trace_hashes,old_db->processed_trace_hashes,old_db->processed_trace_hash_count*32u);
 memcpy(out->processed_trace_hashes+old_db->processed_trace_hash_count*32u,new_db->processed_trace_hashes,new_db->processed_trace_hash_count*32u);
 if(!gbt_prune_merged(out,cancelled,cancel_context))goto fail;
 return 1;
fail:wdnp_gbt_free_database(out);return 0;
}
int wdnp_gbt_merge_databases(const wdnp_gbt_database*a,const wdnp_gbt_database*b,uint32_t decay,wdnp_gbt_database*out){return wdnp_gbt_merge_databases_ex(a,b,decay,NULL,NULL,out);}


/* GBPM v6 persistence. All on-disk integers are little-endian and fixed-width. */
#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif
#define GBPM_HEADER_BYTES 52u
#define GBPM_NODE_BYTES (394u*4u)
#define GBPM_RAW_BYTES 24u
#define GBPM_HIST_HEADER_BYTES 20u
#define GBPM_HIST_RECORD_BYTES 12u
#define GBPM_HASH_HEADER_BYTES 20u
#define GBPM_HASH_BYTES 32u
#define GBPM_MAX_SECTION_BYTES 0xffffffffu
static void wr16(unsigned char*p,uint16_t v){p[0]=(unsigned char)v;p[1]=(unsigned char)(v>>8);}
static void wr32(unsigned char*p,uint32_t v){p[0]=(unsigned char)v;p[1]=(unsigned char)(v>>8);p[2]=(unsigned char)(v>>16);p[3]=(unsigned char)(v>>24);}
static uint32_t gbt_crc32(const unsigned char*p,size_t n){uint32_t c=0xffffffffu;size_t i;unsigned k;for(i=0;i<n;i++){c^=p[i];for(k=0;k<8;k++)c=(c>>1)^(0xedb88320u& (uint32_t)-(int32_t)(c&1u));}return c^0xffffffffu;}
static int gbt_add_size(size_t a,size_t b,size_t*out){if(b>SIZE_MAX-a)return 0;*out=a+b;return 1;}
static int gbt_mul_size(size_t a,size_t b,size_t*out){if(a&&b>SIZE_MAX/a)return 0;*out=a*b;return 1;}
static int gbt_hash_equal(const unsigned char*a,const unsigned char*b){return memcmp(a,b,32)==0;}
static int gbt_has_exact_histogram(const wdnp_gbt_database*d){
 size_t i,j;if(!d||!d->nodes||d->node_count<2)return 0;
 for(i=1;i<d->node_count;i++){uint64_t sum=0;const wdnp_gbt_node*n=&d->nodes[i];
  for(j=0;j<n->gap_len;j++){if(UINT64_MAX-sum<n->gap_counts[j])return 0;sum+=n->gap_counts[j];}
  if(sum!=n->sample_count)return 0;
 }
 return 1;
}
static int gbt_hashes_disjoint(const wdnp_gbt_database*a,const wdnp_gbt_database*b){
 size_t i,j;if(!a||!b||!a->processed_trace_hash_count||!b->processed_trace_hash_count)return 0;
 for(i=0;i<a->processed_trace_hash_count;i++)for(j=0;j<b->processed_trace_hash_count;j++)
  if(gbt_hash_equal(a->processed_trace_hashes+i*32,b->processed_trace_hashes+j*32))return 0;
 return 1;
}
/* Small self-contained SHA-256 implementation keeps GCC/MSVC builds dependency-free. */
typedef struct {uint32_t h[8];uint64_t bits;unsigned char block[64];size_t used;} gbt_sha256;
static const uint32_t gbt_sha_k[64]={
0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u};
static uint32_t gbt_rotr(uint32_t x,unsigned n){return (x>>n)|(x<<(32-n));}
static void gbt_sha_transform(gbt_sha256*s,const unsigned char*b){
 uint32_t w[64],a,c,d,e,f,g,h,x,t1,t2;unsigned i;uint32_t bb;
 for(i=0;i<16;i++)w[i]=((uint32_t)b[i*4]<<24)|((uint32_t)b[i*4+1]<<16)|((uint32_t)b[i*4+2]<<8)|b[i*4+3];
 for(i=16;i<64;i++){uint32_t u=gbt_rotr(w[i-15],7)^gbt_rotr(w[i-15],18)^(w[i-15]>>3);uint32_t v=gbt_rotr(w[i-2],17)^gbt_rotr(w[i-2],19)^(w[i-2]>>10);w[i]=w[i-16]+u+w[i-7]+v;}
 a=s->h[0];bb=s->h[1];c=s->h[2];d=s->h[3];e=s->h[4];f=s->h[5];g=s->h[6];h=s->h[7];
 for(i=0;i<64;i++){uint32_t S1=gbt_rotr(e,6)^gbt_rotr(e,11)^gbt_rotr(e,25),ch=(e&f)^(~e&g);t1=h+S1+ch+gbt_sha_k[i]+w[i];uint32_t S0=gbt_rotr(a,2)^gbt_rotr(a,13)^gbt_rotr(a,22),maj=(a&bb)^(a&c)^(bb&c);t2=S0+maj;h=g;g=f;f=e;e=d+t1;d=c;c=bb;bb=a;a=t1+t2;}
 x=s->h[0];s->h[0]=x+a;s->h[1]+=bb;s->h[2]+=c;s->h[3]+=d;s->h[4]+=e;s->h[5]+=f;s->h[6]+=g;s->h[7]+=h;
}
static void gbt_sha_init(gbt_sha256*s){static const uint32_t iv[8]={0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u};memcpy(s->h,iv,sizeof(iv));s->bits=0;s->used=0;}
static void gbt_sha_update(gbt_sha256*s,const unsigned char*p,size_t n){size_t take;s->bits+=(uint64_t)n*8u;while(n){take=64-s->used;if(take>n)take=n;memcpy(s->block+s->used,p,take);s->used+=take;p+=take;n-=take;if(s->used==64){gbt_sha_transform(s,s->block);s->used=0;}}}
static void gbt_sha_final(gbt_sha256*s,unsigned char out[32]){uint64_t bits=s->bits;unsigned i;s->block[s->used++]=0x80;if(s->used>56){memset(s->block+s->used,0,64-s->used);gbt_sha_transform(s,s->block);s->used=0;}memset(s->block+s->used,0,56-s->used);for(i=0;i<8;i++)s->block[63-i]=(unsigned char)(bits>>(i*8));gbt_sha_transform(s,s->block);for(i=0;i<8;i++){out[i*4]=(unsigned char)(s->h[i]>>24);out[i*4+1]=(unsigned char)(s->h[i]>>16);out[i*4+2]=(unsigned char)(s->h[i]>>8);out[i*4+3]=(unsigned char)s->h[i];}}
static int gbt_hash_file(const char*path,unsigned char out[32]){FILE*f;unsigned char buf[32768];size_t n;gbt_sha256 s;if(!path||(f=fopen(path,"rb"))==NULL)return 0;gbt_sha_init(&s);while((n=fread(buf,1,sizeof(buf),f))>0)gbt_sha_update(&s,buf,n);if(ferror(f)){fclose(f);return 0;}fclose(f);gbt_sha_final(&s,out);return 1;}
static int gbt_populate_trace_hashes(wdnp_gbt_database*d,const char*const*paths,size_t count){
 size_t i,j;unsigned char*h;if(!d||!paths||!count||count>UINT32_MAX)return 0;
 h=(unsigned char*)malloc(count*32u);if(!h)return 0;
 for(i=0;i<count;i++){if(!gbt_hash_file(paths[i],h+i*32)){free(h);return 0;}for(j=0;j<i;j++)if(gbt_hash_equal(h+i*32,h+j*32)){free(h);return 0;}}
 free(d->processed_trace_hashes);d->processed_trace_hashes=h;d->processed_trace_hash_count=count;d->training_session_count=(uint32_t)count;return 1;
}
static int gbt_validate_db(const wdnp_gbt_database*d){
 size_t i,j;if(!d||!d->roots||!d->nodes||d->node_count<2||d->node_count-1>8192||
 d->gap_split_us<1000||d->gap_split_us>20000000||!d->min_bursts||!d->min_sessions||
 d->max_cv_permille<1||d->max_cv_permille>1000||!d->training_session_count||
 (d->processed_trace_hash_count&&d->training_session_count!=d->processed_trace_hash_count)||
 (d->processed_trace_hash_count&&!d->processed_trace_hashes)||
 (d->raw_record_count&&!d->raw_records))return 0;
 if(d->raw_record_count){for(i=0;i<d->raw_record_count;i++){const unsigned char*q=d->raw_records+i*GBPM_RAW_BYTES;if(!rd64(q)||!rd32(q+12)||rd32(q+16)>=d->training_session_count||q[20]>1||rd16(q+22)!=0)return 0;}}
 for(i=0;i<WDNP_GBT_ROOT_COUNT;i++)if(d->roots[i]>=d->node_count)return 0;
 for(i=1;i<d->node_count;i++){
  const wdnp_gbt_node*n=&d->nodes[i];uint64_t sum=0;
  if(n->depth>8||n->root_slot>=WDNP_GBT_ROOT_COUNT||n->p10>n->p50||n->p50>n->p90||n->p90>d->gap_split_us||
  n->sessions>n->bursts||n->bursts>n->sample_count||n->mode2_us>d->gap_split_us||n->mode2_permille>1000||
  ((n->mode2_us==0)!=(n->mode2_permille==0))||n->suffix_link>=i)return 0;
  if(n->depth==0){if(n->sample_count&&d->roots[n->root_slot]!=i)return 0;}else if(!n->suffix_link)return 0;
  if(n->child_count>384u||(n->child_count&&!n->children))return 0;
  for(j=0;j<n->child_count;j++){
   uint32_t ch=n->children[j].node_index;
   if(n->children[j].edge>=384u||(j&&n->children[j-1].edge>=n->children[j].edge)||!ch||ch<=i||ch>=d->node_count)return 0;
  }
  for(j=0;j<n->gap_len;j++){if(!n->gap_values[j]||n->gap_values[j]>d->gap_split_us||!n->gap_counts[j])return 0;if(UINT64_MAX-sum<n->gap_counts[j])return 0;sum+=n->gap_counts[j];}
  (void)sum;
 }
 return 1;
}
int wdnp_gbt_save_database(const wdnp_gbt_database*d,const char*path){
 unsigned char*payload=NULL,*file=NULL,*p;size_t nodes,roots,raw,hist=0,hash=0,base,total,i,j,pos;uint32_t crc;FILE*f=NULL;int ok=0,has_hist;char*tmpname=NULL;size_t pathlen;
 if(!path||!gbt_validate_db(d))return 0;
 nodes=d->node_count-1;if(!gbt_mul_size(nodes,GBPM_NODE_BYTES,&nodes)||!gbt_mul_size(WDNP_GBT_ROOT_COUNT,4,&roots)||
 !gbt_mul_size(d->raw_record_count,GBPM_RAW_BYTES,&raw)||!gbt_mul_size(d->processed_trace_hash_count,32,&hash))return 0;
 for(i=1;i<d->node_count;i++)if(!gbt_add_size(hist,d->nodes[i].gap_len,&hist))return 0;
 if(!gbt_mul_size(hist,GBPM_HIST_RECORD_BYTES,&hist)||nodes>GBPM_MAX_SECTION_BYTES||raw>GBPM_MAX_SECTION_BYTES||hist>GBPM_MAX_SECTION_BYTES||hash>GBPM_MAX_SECTION_BYTES)return 0;
 has_hist=gbt_has_exact_histogram(d);if(!has_hist&&hash)return 0;
 if(!gbt_add_size(roots,nodes,&base)||!gbt_add_size(base,raw,&base)||base>GBPM_MAX_SECTION_BYTES)return 0;
 total=GBPM_HEADER_BYTES;if(!gbt_add_size(total,base,&total)||(has_hist&&!gbt_add_size(total,GBPM_HIST_HEADER_BYTES+hist,&total))||!gbt_add_size(total,hash?GBPM_HASH_HEADER_BYTES+hash:0,&total))return 0;
 payload=(unsigned char*)calloc(base?base:1,1);file=(unsigned char*)malloc(total);if(!payload||!file)goto done;
 p=payload;for(i=0;i<WDNP_GBT_ROOT_COUNT;i++,p+=4)wr32(p,d->roots[i]);
 for(i=1;i<d->node_count;i++){const wdnp_gbt_node*n=&d->nodes[i];uint64_t vals[10]={n->p10,n->p50,n->p90,n->bursts,n->sessions,n->sample_count,n->flags,n->suffix_link,n->mode2_us,n->mode2_permille};for(j=0;j<384;j++,p+=4)wr32(p,wdnp_gbt_child_get(n,(uint16_t)j));for(j=0;j<10;j++,p+=4){if(vals[j]>UINT32_MAX)goto done;wr32(p,(uint32_t)vals[j]);}}
 if(raw)memcpy(p,d->raw_records,raw);
 crc=gbt_crc32(payload,base);
 memset(file,0,GBPM_HEADER_BYTES);memcpy(file,"GBPM",4);wr16(file+4,6);wr16(file+6,GBPM_HEADER_BYTES);wr32(file+8,GBPM_NODE_BYTES);wr32(file+12,(uint32_t)(d->node_count-1));wr32(file+16,d->gap_split_us);wr32(file+20,d->min_bursts);wr32(file+24,d->min_sessions);wr32(file+28,d->max_cv_permille);wr32(file+32,WDNP_GBT_ROOT_COUNT);wr32(file+36,d->training_session_count);wr32(file+40,(uint32_t)d->raw_record_count);wr32(file+44,(uint32_t)raw);wr32(file+48,crc);
 memcpy(file+GBPM_HEADER_BYTES,payload,base);pos=GBPM_HEADER_BYTES+base;
 if(has_hist){p=file+pos;memcpy(p,"GBMH",4);wr32(p+4,1);wr32(p+8,(uint32_t)(hist/12));wr32(p+12,(uint32_t)hist);
  {unsigned char*hp=p+20;for(i=1;i<d->node_count;i++){const wdnp_gbt_node*n=&d->nodes[i];for(j=0;j<n->gap_len;j++){if(n->gap_values[j]>UINT32_MAX||n->gap_counts[j]>UINT32_MAX)goto done;wr32(hp,(uint32_t)i);wr32(hp+4,(uint32_t)n->gap_values[j]);wr32(hp+8,(uint32_t)n->gap_counts[j]);hp+=12;}}wr32(p+16,gbt_crc32(p+20,hist));}
  pos+=20+hist;
 }
 if(hash){p=file+pos;memcpy(p,"GBTH",4);wr32(p+4,1);wr32(p+8,(uint32_t)d->processed_trace_hash_count);wr32(p+12,(uint32_t)hash);memcpy(p+20,d->processed_trace_hashes,hash);wr32(p+16,gbt_crc32(p+20,hash));pos+=20+hash;}
 if(pos!=total)goto done;
 pathlen=strlen(path);if(pathlen>SIZE_MAX-5)goto done;tmpname=(char*)malloc(pathlen+5);if(!tmpname)goto done;memcpy(tmpname,path,pathlen);memcpy(tmpname+pathlen,".tmp",5);
 f=fopen(tmpname,"wb");if(!f)goto done;if(fwrite(file,1,total,f)!=total||fflush(f)!=0)goto done;
#if defined(_WIN32)
 if(_commit(_fileno(f))!=0)goto done;
#else
 if(fsync(fileno(f))!=0)goto done;
#endif
 if(fclose(f)!=0){f=NULL;goto done;}f=NULL;
#if defined(_WIN32)
 if(!MoveFileExA(tmpname,path,MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))goto done;
#else
 if(rename(tmpname,path)!=0)goto done;
#endif
 ok=1;
done:if(f)fclose(f);if(!ok&&tmpname)remove(tmpname);free(tmpname);free(payload);free(file);return ok;
}
int wdnp_gbt_load_database(const char*path,wdnp_gbt_database*out){
 FILE*f=NULL;long flen;unsigned char*raw=NULL,*payload,*ext;size_t size,base,off,i,j,hash_count=0;uint32_t node_count,raw_count,raw_bytes,hist_count=0,hist_bytes=0;uint32_t*hist_sum=NULL;int have_hist=0,have_hash=0;wdnp_gbt_database d;
 if(!path||!out)return 0;
 memset(out,0,sizeof(*out));memset(&d,0,sizeof(d));f=fopen(path,"rb");if(!f)return 0;
 if(fseek(f,0,SEEK_END)||(flen=ftell(f))<GBPM_HEADER_BYTES||fseek(f,0,SEEK_SET))goto bad;
 size=(size_t)flen;raw=(unsigned char*)malloc(size);if(!raw||fread(raw,1,size,f)!=size)goto bad;fclose(f);f=NULL;
 if(memcmp(raw,"GBPM",4)||rd16(raw+4)!=6||rd16(raw+6)!=GBPM_HEADER_BYTES||rd32(raw+8)!=GBPM_NODE_BYTES||rd32(raw+32)!=WDNP_GBT_ROOT_COUNT)goto bad;
 node_count=rd32(raw+12);raw_count=rd32(raw+40);raw_bytes=rd32(raw+44);
 if(!node_count||node_count>8192||rd32(raw+16)<1000||rd32(raw+16)>20000000||!rd32(raw+20)||!rd32(raw+24)||rd32(raw+28)<1||rd32(raw+28)>1000||!rd32(raw+36)||raw_count>GBPM_MAX_SECTION_BYTES/GBPM_RAW_BYTES||raw_bytes!=raw_count*GBPM_RAW_BYTES)goto bad;
 if(!gbt_mul_size(node_count,GBPM_NODE_BYTES,&base)||!gbt_add_size(base,WDNP_GBT_ROOT_COUNT*4u,&base)||!gbt_add_size(base,raw_bytes,&base)||base>size-GBPM_HEADER_BYTES)goto bad;
 payload=raw+GBPM_HEADER_BYTES;if(gbt_crc32(payload,base)!=rd32(raw+48))goto bad;
 d.gap_split_us=rd32(raw+16);d.min_bursts=rd32(raw+20);d.min_sessions=rd32(raw+24);d.max_cv_permille=rd32(raw+28);d.training_session_count=rd32(raw+36);
 d.roots=(uint32_t*)calloc(WDNP_GBT_ROOT_COUNT,sizeof(uint32_t));d.nodes=(wdnp_gbt_node*)calloc((size_t)node_count+1,sizeof(wdnp_gbt_node));if(!d.roots||!d.nodes)goto bad;d.node_count=d.node_capacity=(size_t)node_count+1;
 off=0;for(i=0;i<WDNP_GBT_ROOT_COUNT;i++,off+=4)d.roots[i]=rd32(payload+off);
 for(i=1;i<=node_count;i++){wdnp_gbt_node*n=&d.nodes[i];uint32_t vals[394];for(j=0;j<394;j++,off+=4)vals[j]=rd32(payload+off);for(j=0;j<384;j++)if(vals[j]&&!wdnp_gbt_child_set(n,(uint16_t)j,vals[j]))goto bad;n->p10=vals[384];n->p50=vals[385];n->p90=vals[386];n->bursts=vals[387];n->sessions=vals[388];n->sample_count=vals[389];n->flags=vals[390];n->suffix_link=vals[391];n->mode2_us=vals[392];n->mode2_permille=vals[393];n->direction=(uint8_t)((n->flags&WDNP_GBT_FLAG_DIRECTION_IN)!=0);n->root_slot=0;}
 if(raw_bytes){d.raw_records=(uint8_t*)malloc(raw_bytes);if(!d.raw_records)goto bad;memcpy(d.raw_records,payload+off,raw_bytes);d.raw_record_count=raw_count;off+=raw_bytes;}
 ext=payload+base;size-=GBPM_HEADER_BYTES+base;
 if(size&&size>=20&&!memcmp(ext,"GBMH",4)){
  if(rd32(ext+4)!=1)goto bad;
  hist_count=rd32(ext+8);hist_bytes=rd32(ext+12);
  if(hist_count>GBPM_MAX_SECTION_BYTES/12||hist_bytes!=hist_count*12u||size<20u+hist_bytes||gbt_crc32(ext+20,hist_bytes)!=rd32(ext+16))goto bad;
  have_hist=1;hist_sum=(uint32_t*)calloc((size_t)node_count+1,sizeof(uint32_t));if(!hist_sum)goto bad;
  for(i=0;i<hist_count;i++){const unsigned char*q=ext+20+i*12;uint32_t ni=rd32(q),gap=rd32(q+4),count=rd32(q+8);wdnp_gbt_node*n;if(!ni||ni>node_count||!gap||gap>d.gap_split_us||!count)goto bad;n=&d.nodes[ni];for(j=0;j<n->gap_len;j++)if(n->gap_values[j]==gap)goto bad;if(n->gap_len==n->gap_cap){size_t cap=n->gap_cap?n->gap_cap*2:8;uint64_t*v=(uint64_t*)realloc(n->gap_values,cap*sizeof(uint64_t));uint64_t*k;if(!v)goto bad;n->gap_values=v;k=(uint64_t*)realloc(n->gap_counts,cap*sizeof(uint64_t));if(!k)goto bad;n->gap_counts=k;n->gap_cap=cap;}n->gap_values[n->gap_len]=gap;n->gap_counts[n->gap_len]=count;n->gap_len++;if(UINT32_MAX-hist_sum[ni]<count)goto bad;hist_sum[ni]+=count;}
  for(i=1;i<=node_count;i++)if(hist_sum[i]!=(uint32_t)d.nodes[i].sample_count)goto bad;
  ext+=20+hist_bytes;size-=20+hist_bytes;
 }
 if(size){
  if(!have_hist||size<20||memcmp(ext,"GBTH",4)||rd32(ext+4)!=1)goto bad;
  hash_count=rd32(ext+8);if(!hash_count||hash_count!=d.training_session_count||hash_count>GBPM_MAX_SECTION_BYTES/32||rd32(ext+12)!=hash_count*32u||size!=20u+hash_count*32u||gbt_crc32(ext+20,hash_count*32u)!=rd32(ext+16))goto bad;
  d.processed_trace_hashes=(uint8_t*)malloc(hash_count*32u);if(!d.processed_trace_hashes)goto bad;memcpy(d.processed_trace_hashes,ext+20,hash_count*32u);d.processed_trace_hash_count=hash_count;
  for(i=0;i<hash_count;i++)for(j=0;j<i;j++)if(gbt_hash_equal(d.processed_trace_hashes+i*32,d.processed_trace_hashes+j*32))goto bad;
  have_hash=1;size=0;
 }
 if(size||(have_hash&&hash_count!=d.training_session_count))goto bad;
 /* Recover each node's root slot and path from the trie; reject cycles/orphans. */
 {unsigned char*seen=(unsigned char*)calloc((size_t)node_count+1,1);size_t*stack=(size_t*)malloc(((size_t)node_count+1)*sizeof(size_t));uint16_t*rootslot=(uint16_t*)malloc(((size_t)node_count+1)*sizeof(uint16_t));uint8_t*depth=(uint8_t*)malloc((size_t)node_count+1);if(!seen||!stack||!rootslot||!depth){free(seen);free(stack);free(rootslot);free(depth);goto bad;}
  for(i=0;i<WDNP_GBT_ROOT_COUNT;i++)if(d.roots[i]){size_t ni=d.roots[i];if(ni>node_count||seen[ni]){free(seen);free(stack);free(rootslot);free(depth);goto bad;}seen[ni]=1;rootslot[ni]=(uint16_t)i;depth[ni]=0;d.nodes[ni].root_slot=(uint16_t)i;d.nodes[ni].depth=0;stack[0]=ni;{size_t sp=1;while(sp){size_t pi=stack[--sp];wdnp_gbt_node*pn=&d.nodes[pi];for(j=0;j<pn->child_count;j++){size_t ci=pn->children[j].node_index;if(ci<=pi||ci>node_count||seen[ci]||depth[pi]>=8){free(seen);free(stack);free(rootslot);free(depth);goto bad;}seen[ci]=1;rootslot[ci]=rootslot[pi];depth[ci]=(uint8_t)(depth[pi]+1);d.nodes[ci].root_slot=rootslot[ci];d.nodes[ci].depth=depth[ci];if(depth[pi])memcpy(d.nodes[ci].edge,d.nodes[pi].edge,depth[pi]*sizeof(uint16_t));d.nodes[ci].edge[depth[pi]]=pn->children[j].edge;stack[sp++]=ci;}}}}
  for(i=1;i<=node_count;i++)if(!seen[i]&&!(node_count==1&&i==1&&d.nodes[i].sample_count==0)){free(seen);free(stack);free(rootslot);free(depth);goto bad;}
  free(seen);free(stack);free(rootslot);free(depth);
 }
 /* Verify root direction, suffix link direction, and all packed-node invariants. */
 for(i=0;i<WDNP_GBT_ROOT_COUNT;i++)if(d.roots[i]&&((d.nodes[d.roots[i]].flags&WDNP_GBT_FLAG_DIRECTION_IN)!=(i/(256u*16u)?WDNP_GBT_FLAG_DIRECTION_IN:0)))goto bad;
 for(i=1;i<=node_count;i++){wdnp_gbt_node*n=&d.nodes[i];if(n->p10>n->p50||n->p50>n->p90||n->p90>d.gap_split_us||n->sessions>n->bursts||n->bursts>n->sample_count||n->suffix_link>=i||n->mode2_us>d.gap_split_us||n->mode2_permille>1000||((n->mode2_us==0)!=(n->mode2_permille==0))||(n->flags&~(WDNP_GBT_FLAG_ELIGIBLE|WDNP_GBT_FLAG_DIRECTION_IN|(0xFu<<8)))||((n->flags&(0xFu<<8))&&!(n->flags&WDNP_GBT_FLAG_ELIGIBLE)))goto bad;if(n->suffix_link&&((d.nodes[n->suffix_link].flags^n->flags)&WDNP_GBT_FLAG_DIRECTION_IN))goto bad;for(j=0;j<n->child_count;j++)if((d.nodes[n->children[j].node_index].flags^n->flags)&WDNP_GBT_FLAG_DIRECTION_IN)goto bad;}
 if(d.raw_record_count){for(i=0;i<d.raw_record_count;i++){const unsigned char*q=d.raw_records+i*GBPM_RAW_BYTES;if(!rd64(q)||!rd32(q+12)||rd32(q+16)>=d.training_session_count||q[20]>1||rd16(q+22)!=0)goto bad;}}
 if(!gbt_validate_db(&d))goto bad;
 free(hist_sum);free(raw);*out=d;return 1;
bad:if(f)fclose(f);free(hist_sum);free(raw);wdnp_gbt_free_database(&d);return 0;
}
