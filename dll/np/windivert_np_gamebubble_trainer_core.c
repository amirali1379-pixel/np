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
int wdnp_gbt_iter_trace(const char *path,wdnp_gbt_record **out,size_t *count,int *recovered){FILE*f;long sz;unsigned char h[32],tail[24];uint64_t body,n,i;int footer=0;wdnp_gbt_record*a=NULL;if(!path||!out||!count)return 0;*out=NULL;*count=0;if(recovered)*recovered=0;f=fopen(path,"rb");if(!f)return 0;if(fseek(f,0,SEEK_END)||((sz=ftell(f))<32)||fseek(f,0,SEEK_SET)||fread(h,1,32,f)!=32)goto bad;if(rd32(h)!=GBTR_MAGIC||rd16(h+4)!=1||rd16(h+6)!=32||rd32(h+8)!=20||rd32(h+12)||rd64(h+16)||rd64(h+24))goto bad;body=(uint64_t)sz-32;if(body>=24){if(fseek(f,sz-24,SEEK_SET)||fread(tail,1,24,f)!=24)goto bad;if(rd32(tail)==GBTR_FOOTER_MAGIC){if(rd32(tail+4)!=24)goto bad;footer=1;body-=24;if(body%20)goto bad;n=body/20;if(rd64(tail+8)!=n)goto bad;uint64_t dropped=rd64(tail+16);if(dropped&&recovered)*recovered=1;}}
if(!footer){n=body/20;if(recovered)*recovered=1;}if(n>SIZE_MAX/sizeof(*a))goto bad;a=(wdnp_gbt_record*)calloc((size_t)n,sizeof(*a));if(n&&!a)goto bad;if(fseek(f,32,SEEK_SET))goto bad;for(i=0;i<n;i++){unsigned char r[20];if(fread(r,1,20,f)!=20)goto bad;a[i].timestamp_us=rd64(r);a[i].flow_id=rd32(r+8);a[i].packet_size=rd32(r+12);a[i].direction=r[16];a[i].protocol=r[17];if(!a[i].timestamp_us||!a[i].packet_size||a[i].direction>1||rd16(r+18))goto bad;}fclose(f);*out=a;*count=(size_t)n;return 1;bad:free(a);fclose(f);return 0;}
int wdnp_gbt_trace_drop_stats(const char*path,uint64_t*complete,uint64_t*dropped){FILE*f;long size;unsigned char tail[24];if(complete)*complete=0;if(dropped)*dropped=0;f=fopen(path,"rb");if(!f)return 0;if(fseek(f,0,SEEK_END)||(size=ftell(f))<56||fseek(f,-24,SEEK_END)||fread(tail,1,24,f)!=24){fclose(f);return 0;}fclose(f);if(rd32(tail)!=GBTR_FOOTER_MAGIC)return 0;if(complete)*complete=rd64(tail+8);if(dropped)*dropped=rd64(tail+16);return 1;}
static int cmp_record(const void*x,const void*y){const wdnp_gbt_record*a=x,*b=y;if(a->session_index!=b->session_index)return a->session_index<b->session_index?-1:1;if(a->flow_id!=b->flow_id)return a->flow_id<b->flow_id?-1:1;if(a->direction!=b->direction)return a->direction<b->direction?-1:1;if(a->protocol!=b->protocol)return a->protocol<b->protocol?-1:1;if(a->timestamp_us!=b->timestamp_us)return a->timestamp_us<b->timestamp_us?-1:1;return 0;}

static int stable_sort_records(wdnp_gbt_record *a,size_t n){
    wdnp_gbt_record *tmp; size_t width,left,mid,right,i,j,k;
    if(n<2)return 1;
    tmp=(wdnp_gbt_record*)malloc(n*sizeof(*tmp)); if(!tmp)return 0;
    for(width=1;width<n;){
        for(left=0;left<n;left+=2*width){mid=left+width;if(mid>n)mid=n;right=mid+width;if(right>n)right=n;i=left;j=mid;k=left;
            while(i<mid&&j<right)tmp[k++]=cmp_record(&a[i],&a[j])<=0?a[i++]:a[j++];
            while(i<mid)tmp[k++]=a[i++];
            while(j<right)tmp[k++]=a[j++];
        }
        memcpy(a,tmp,n*sizeof(*a));if(width>n/2)break;width*=2;
    }
    free(tmp);return 1;
}
static int node_key_equal(const wdnp_gbt_node*n,uint16_t root,const uint16_t*path,unsigned depth){return n->root_slot==root&&n->depth==depth&&(!depth||memcmp(n->edge,path,depth*sizeof(uint16_t))==0);}
static uint64_t node_hash(uint16_t root,const uint16_t*path,unsigned depth){uint64_t h=1469598103934665603ull;unsigned i;h=(h^root)*1099511628211ull;h=(h^depth)*1099511628211ull;for(i=0;i<depth;i++)h=(h^path[i])*1099511628211ull;return h;}
static int index_rebuild(wdnp_gbt_database*d,size_t capacity){size_t*slots=(size_t*)calloc(capacity,sizeof(size_t));size_t i;if(!slots)return 0;for(i=1;i<d->node_count;i++){wdnp_gbt_node*n=&d->nodes[i];size_t p=(size_t)node_hash(n->root_slot,n->edge,n->depth)&(capacity-1);while(slots[p])p=(p+1)&(capacity-1);slots[p]=i;}free(d->index_slots);d->index_slots=slots;d->index_capacity=capacity;return 1;}
static size_t find_node(wdnp_gbt_database*d,uint16_t root,const uint16_t*path,unsigned depth,int create,uint8_t direction){size_t p;if(!d->index_capacity){if(!create){size_t i;for(i=1;i<d->node_count;i++)if(node_key_equal(&d->nodes[i],root,path,depth))return i;return 0;}if(!index_rebuild(d,512))return 0;}if(create&&(d->node_count+1)*10>d->index_capacity*7){if(d->index_capacity>SIZE_MAX/2||!index_rebuild(d,d->index_capacity*2))return 0;}p=(size_t)node_hash(root,path,depth)&(d->index_capacity-1);while(d->index_slots[p]){size_t i=d->index_slots[p];if(node_key_equal(&d->nodes[i],root,path,depth))return i;p=(p+1)&(d->index_capacity-1);}if(!create)return 0;if(d->node_count==d->node_capacity){size_t nc=d->node_capacity?d->node_capacity*2:256;wdnp_gbt_node*q=(wdnp_gbt_node*)realloc(d->nodes,nc*sizeof(*q));if(!q)return 0;memset(q+d->node_capacity,0,(nc-d->node_capacity)*sizeof(*q));d->nodes=q;d->node_capacity=nc;} {size_t i=d->node_count++;memset(&d->nodes[i],0,sizeof(d->nodes[i]));d->nodes[i].root_slot=root;d->nodes[i].depth=(uint8_t)depth;d->nodes[i].direction=direction;if(depth)memcpy(d->nodes[i].edge,path,depth*sizeof(uint16_t));d->index_slots[p]=i;return i;}}
static int add_gap(wdnp_gbt_node*n,uint64_t gap){size_t i;for(i=0;i<n->gap_len;i++)if(n->gap_values[i]==gap){n->gap_counts[i]++;n->sample_count++;return 1;}if(n->gap_len==n->gap_cap){size_t c=n->gap_cap?n->gap_cap*2:8;uint64_t*v=(uint64_t*)realloc(n->gap_values,c*sizeof(uint64_t));uint64_t*k;if(!v)return 0;n->gap_values=v;k=(uint64_t*)realloc(n->gap_counts,c*sizeof(uint64_t));if(!k)return 0;n->gap_counts=k;n->gap_cap=c;}n->gap_values[n->gap_len]=gap;n->gap_counts[n->gap_len]=1;n->gap_len++;n->sample_count++;return 1;}
static uint64_t cluster_quantile(const wdnp_gbt_node*n,size_t begin,size_t end,uint64_t target){size_t i;uint64_t acc=0;for(i=begin;i<end;i++){acc+=n->gap_counts[i];if(acc>=target)return n->gap_values[i];}return 0;}
static void cluster_stats(const wdnp_gbt_node*n,size_t begin,size_t end,uint64_t weight,uint64_t*p10,uint64_t*p50,uint64_t*p90,int*stable,uint32_t maxcv){*p10=cluster_quantile(n,begin,end,(weight+9)/10);*p50=cluster_quantile(n,begin,end,(weight+1)/2);*p90=cluster_quantile(n,begin,end,(weight*9+9)/10);*stable=*p50&&((*p90-*p10)*1000ull<=((uint64_t)maxcv*(*p50)));}
static int summarize(wdnp_gbt_node*n,uint32_t maxcv){size_t i,j,split=0;uint64_t total=0,left_count,right_count,secondary_count;double best=HUGE_VAL,best_left=0,best_right=0,*sum=NULL,*square=NULL;uint64_t*weight=NULL;int stable=0;for(i=0;i<n->gap_len;i++)total+=n->gap_counts[i];for(i=0;i<n->gap_len;i++){size_t b=i;for(j=i+1;j<n->gap_len;j++)if(n->gap_values[j]<n->gap_values[b])b=j;if(b!=i){uint64_t v=n->gap_values[i],c=n->gap_counts[i];n->gap_values[i]=n->gap_values[b];n->gap_counts[i]=n->gap_counts[b];n->gap_values[b]=v;n->gap_counts[b]=c;}}
if(n->gap_len>=2){sum=(double*)calloc(n->gap_len+1,sizeof(double));square=(double*)calloc(n->gap_len+1,sizeof(double));weight=(uint64_t*)calloc(n->gap_len+1,sizeof(uint64_t));if(!sum||!square||!weight){free(sum);free(square);free(weight);return -1;}for(i=0;i<n->gap_len;i++){double l=log((double)n->gap_values[i]);weight[i+1]=weight[i]+n->gap_counts[i];sum[i+1]=sum[i]+l*n->gap_counts[i];square[i+1]=square[i]+l*l*n->gap_counts[i];}for(i=1;i<n->gap_len;i++){uint64_t lc=weight[i],rc=total-lc;double ls=sum[i],rs=sum[n->gap_len]-ls,lc_log,rc_log,cost;if(lc*4<total||rc*4<total)continue;lc_log=ls/(double)lc;rc_log=rs/(double)rc;if(rc_log-lc_log<=log(1.30))continue;cost=(square[i]-ls*ls/(double)lc)+((square[n->gap_len]-square[i])-rs*rs/(double)rc);if(cost<best){best=cost;split=i;best_left=lc_log;best_right=rc_log;}}free(sum);free(square);free(weight);}
if(split){left_count=0;for(i=0;i<split;i++)left_count+=n->gap_counts[i];right_count=total-left_count;if(left_count>=right_count){cluster_stats(n,0,split,left_count,&n->p10,&n->p50,&n->p90,&stable,maxcv);secondary_count=right_count;n->mode2_us=(uint64_t)floor(exp(best_right)+0.5);}else{cluster_stats(n,split,n->gap_len,right_count,&n->p10,&n->p50,&n->p90,&stable,maxcv);secondary_count=left_count;n->mode2_us=(uint64_t)floor(exp(best_left)+0.5);}n->mode2_permille=(uint32_t)((secondary_count*1000+total/2)/total);{uint64_t a,b,c;int secondary_stable;if(left_count>=right_count)cluster_stats(n,split,n->gap_len,right_count,&a,&b,&c,&secondary_stable,maxcv);else cluster_stats(n,0,split,left_count,&a,&b,&c,&secondary_stable,maxcv);return stable&&secondary_stable;}}
cluster_stats(n,0,n->gap_len,total,&n->p10,&n->p50,&n->p90,&stable,maxcv);return stable;}
static int path_blob_less(const uint16_t*a,const uint16_t*b,unsigned depth){unsigned i;for(i=0;i<depth;i++){unsigned alo=a[i]&255u,blo=b[i]&255u,ahi=a[i]>>8,bhi=b[i]>>8;if(alo!=blo)return alo<blo;if(ahi!=bhi)return ahi<bhi;}return 0;}
static int path_tuple_compare(const uint16_t*a,const uint16_t*b,unsigned depth){unsigned i;for(i=0;i<depth;i++)if(a[i]!=b[i])return a[i]<b[i]?-1:1;return 0;}
static int node_rank_before(const wdnp_gbt_node*a,const wdnp_gbt_node*b){if(a->sample_count!=b->sample_count)return a->sample_count>b->sample_count;if(a->depth!=b->depth)return a->depth<b->depth;if(a->root_slot!=b->root_slot)return a->root_slot<b->root_slot;return path_blob_less(a->edge,b->edge,a->depth);}
static int key_order(const void*aa,const void*bb,void*ctx){wdnp_gbt_database*d=ctx;size_t a=*(const size_t*)aa,b=*(const size_t*)bb;wdnp_gbt_node*x=&d->nodes[a],*y=&d->nodes[b];if(x->depth!=y->depth)return x->depth<y->depth?-1:1;if(x->root_slot!=y->root_slot)return x->root_slot<y->root_slot?-1:1;return path_tuple_compare(x->edge,y->edge,x->depth);}
/* Portable stable merge sort avoids qsort_r ABI differences and quadratic ranking. */
static int sort_indices(size_t*v,size_t n,wdnp_gbt_database*d,int rank){size_t width,left,mid,right,i,j,k;size_t*tmp;if(n<2)return 1;tmp=(size_t*)malloc(n*sizeof(size_t));if(!tmp)return 0;for(width=1;width<n;){for(left=0;left<n;left+=2*width){mid=left+width;if(mid>n)mid=n;right=mid+width;if(right>n)right=n;i=left;j=mid;k=left;while(i<mid&&j<right){int cmp;if(rank){wdnp_gbt_node*a=&d->nodes[v[i]],*b=&d->nodes[v[j]];cmp=node_rank_before(a,b)?-1:(node_rank_before(b,a)?1:0);}else cmp=key_order(&v[i],&v[j],d);tmp[k++]=cmp<=0?v[i++]:v[j++];}while(i<mid)tmp[k++]=v[i++];while(j<right)tmp[k++]=v[j++];}memcpy(v,tmp,n*sizeof(size_t));if(width>n/2)break;width*=2;}free(tmp);return 1;}
static size_t find_compact_node(const wdnp_gbt_node *nodes,size_t count,uint16_t root,const uint16_t *path,unsigned depth){size_t i;for(i=1;i<count;i++)if(node_key_equal(&nodes[i],root,path,depth))return i;return 0;}
int wdnp_gbt_build_database(const char*const*paths,size_t pc,const wdnp_gbt_config*c,wdnp_gbt_database*out){wdnp_gbt_record*all=NULL;size_t total=0,cap=0,p,i,j,k;size_t *order=NULL,*selected=NULL,selected_n=0;unsigned char*keep=NULL;uint32_t blocks=0;if(!paths||!pc||pc>UINT32_MAX||!c||!out||c->gap_split_us<1000||c->gap_split_us>20000000||!c->min_bursts||!c->min_sessions||c->max_cv_permille<1||c->max_cv_permille>1000)return 0;memset(out,0,sizeof(*out));out->gap_split_us=c->gap_split_us;out->min_bursts=c->min_bursts;out->min_sessions=c->min_sessions;out->max_cv_permille=c->max_cv_permille;out->roots=(uint32_t*)calloc(WDNP_GBT_ROOT_COUNT,sizeof(uint32_t));out->nodes=(wdnp_gbt_node*)calloc(256,sizeof(wdnp_gbt_node));if(!out->roots||!out->nodes)goto fail;out->node_capacity=256;out->node_count=1;
for(p=0;p<pc;p++){uint64_t complete=0,dropped=0;if(wdnp_gbt_trace_drop_stats(paths[p],&complete,&dropped)){uint64_t total;if(dropped>UINT64_MAX-complete)goto fail;total=complete+dropped;if(total&&dropped>total/100)goto fail;}wdnp_gbt_record*r=NULL;size_t n=0;if(!wdnp_gbt_iter_trace(paths[p],&r,&n,NULL))goto fail;if(total+n>SIZE_MAX/sizeof(*all)){free(r);goto fail;}if(total+n>cap){size_t nc=cap?cap:1024;while(nc<total+n){if(nc>SIZE_MAX/2){free(r);goto fail;}nc*=2;}wdnp_gbt_record*q=(wdnp_gbt_record*)realloc(all,nc*sizeof(*q));if(!q){free(r);goto fail;}all=q;cap=nc;}for(size_t z=0;z<n;z++)r[z].session_index=(uint32_t)(p+1);if(n)memcpy(all+total,r,n*sizeof(*r));total+=n;free(r);}if(!stable_sort_records(all,total))goto fail;
/* Build burst segments by flow/direction/protocol and timestamp gaps. */
i=0;while(i<total){size_t group_end=i+1;while(group_end<total&&all[group_end].session_index==all[i].session_index&&all[group_end].flow_id==all[i].flow_id&&all[group_end].direction==all[i].direction&&all[group_end].protocol==all[i].protocol)group_end++;size_t seg=i;while(seg<group_end){size_t end=seg+1;while(end<group_end&&all[end].timestamp_us>all[end-1].timestamp_us&&all[end].timestamp_us-all[end-1].timestamp_us<=c->gap_split_us)end++;if(end-seg>=2){uint64_t first=all[seg].timestamp_us;uint64_t lastblock=UINT64_MAX;for(j=seg;j+1<end;j++){uint64_t bi=(all[j].timestamp_us-first)/GBTR_BLOCK_US;if(bi!=lastblock){blocks++;lastblock=bi;}}
for(j=seg;j+1<end;j++){uint16_t path[8];unsigned depth;uint32_t root=((uint32_t)all[j].direction*256u+all[j].protocol)*16u+wdnp_gbt_size_bucket(all[j].packet_size);uint16_t root16=(uint16_t)root;uint64_t gap=all[j+1].timestamp_us-all[j].timestamp_us;if(!gap||gap>c->gap_split_us)break;for(depth=0;depth<8&&j+depth+1<end;depth++){size_t ni;uint64_t g=all[j+depth+1].timestamp_us-all[j+depth].timestamp_us;if(!g||g>c->gap_split_us)break;ni=find_node(out,root16,path,depth,1,all[j].direction);if(!ni||!add_gap(&out->nodes[ni],g))goto fail;if(depth==7)break;path[depth]=(uint16_t)(wdnp_gbt_gap_bucket(g)*16u+wdnp_gbt_size_bucket(all[j+depth+1].packet_size));}}
}seg=end;}i=group_end;}
/* Second pass counts one support per (burst, ten-second block) and one per session. */
for(p=0;p<pc;p++){wdnp_gbt_record*r=NULL;size_t n=0;if(!wdnp_gbt_iter_trace(paths[p],&r,&n,NULL)){free(r);goto fail;}for(size_t z=0;z<n;z++)r[z].session_index=(uint32_t)(p+1);if(!stable_sort_records(r,n)){free(r);goto fail;}i=0;while(i<n){size_t ge=i+1;while(ge<n&&r[ge].flow_id==r[i].flow_id&&r[ge].direction==r[i].direction&&r[ge].protocol==r[i].protocol)ge++;size_t s=i;while(s<ge){size_t e=s+1;while(e<ge&&r[e].timestamp_us>r[e-1].timestamp_us&&r[e].timestamp_us-r[e-1].timestamp_us<=c->gap_split_us)e++;if(e-s>=2){uint64_t first=r[s].timestamp_us;for(j=s;j+1<e;j++){uint16_t path[8];unsigned d;uint16_t root=(uint16_t)(((uint32_t)r[j].direction*256u+r[j].protocol)*16u+wdnp_gbt_size_bucket(r[j].packet_size));for(d=0;d<8&&j+d+1<e;d++){uint64_t gap=r[j+d+1].timestamp_us-r[j+d].timestamp_us;size_t ni;if(!gap||gap>c->gap_split_us)break;ni=find_node(out,root,path,d,0,r[j].direction);if(ni){wdnp_gbt_node*nd=&out->nodes[ni];uint64_t block=(r[j+d].timestamp_us-first)/GBTR_BLOCK_US;uint64_t burst_id=((uint64_t)(p+1)<<32)|(uint32_t)(s+1);if(nd->last_burst_id!=burst_id||nd->last_block_index!=block){nd->bursts++;nd->last_burst_id=burst_id;nd->last_block_index=block;}if(nd->last_session!=(uint32_t)(p+1)){nd->sessions++;nd->last_session=(uint32_t)(p+1);}}if(d==7)break;path[d]=(uint16_t)(wdnp_gbt_gap_bucket(gap)*16u+wdnp_gbt_size_bucket(r[j+d+1].packet_size));}}}s=e;}i=ge;}free(r);}
/* Prune to the strongest 4096 nodes per direction while preserving parents. */
keep=(unsigned char*)calloc(out->node_count,1);if(!keep)goto fail;for(unsigned dir=0;dir<2;dir++){size_t cnt=0;for(i=1;i<out->node_count;i++)if(out->nodes[i].direction==dir&&out->nodes[i].sample_count)cnt++;order=(size_t*)malloc(cnt*sizeof(size_t));if(cnt&&!order)goto fail;k=0;for(i=1;i<out->node_count;i++)if(out->nodes[i].direction==dir&&out->nodes[i].sample_count)order[k++]=i;if(!sort_indices(order,cnt,out,1))goto fail;if(cnt>WDNP_GBT_MAX_NODES_PER_DIRECTION)cnt=WDNP_GBT_MAX_NODES_PER_DIRECTION;for(i=0;i<cnt;i++)keep[order[i]]=1;free(order);order=NULL;}
for(i=1;i<out->node_count;i++)if(keep[i]&&out->nodes[i].depth){wdnp_gbt_node*n=&out->nodes[i];size_t parent=find_node(out,n->root_slot,n->edge,n->depth-1,0,n->direction);if(!parent||!keep[parent])goto fail;}
for(i=1;i<out->node_count;i++)if(keep[i])selected_n++;
selected=(size_t*)malloc(selected_n*sizeof(size_t));if(selected_n&&!selected)goto fail;k=0;for(i=1;i<out->node_count;i++)if(keep[i])selected[k++]=i;if(!sort_indices(selected,selected_n,out,0))goto fail;
{size_t new_capacity=selected_n?selected_n+1:2;wdnp_gbt_node*newnodes=(wdnp_gbt_node*)calloc(new_capacity,sizeof(*newnodes));uint32_t*newroots=(uint32_t*)calloc(WDNP_GBT_ROOT_COUNT,sizeof(uint32_t));if(!newnodes||!newroots){free(newnodes);free(newroots);goto fail;}for(i=0;i<selected_n;i++){wdnp_gbt_node*src=&out->nodes[selected[i]],*dst=&newnodes[i+1];*dst=*src;dst->gap_values=NULL;dst->gap_counts=NULL;dst->gap_cap=dst->gap_len=0;dst->last_burst_id=0;dst->last_block_index=0;dst->last_session=0;dst->suffix_link=0;memset(dst->children,0,sizeof(dst->children));if(src->gap_len){dst->gap_values=(uint64_t*)malloc(src->gap_len*sizeof(uint64_t));dst->gap_counts=(uint64_t*)malloc(src->gap_len*sizeof(uint64_t));if(!dst->gap_values||!dst->gap_counts){free(newnodes);free(newroots);goto fail;}memcpy(dst->gap_values,src->gap_values,src->gap_len*sizeof(uint64_t));memcpy(dst->gap_counts,src->gap_counts,src->gap_len*sizeof(uint64_t));dst->gap_len=dst->gap_cap=src->gap_len;}int stable=summarize(dst,c->max_cv_permille);if(stable<0){free(newnodes);free(newroots);goto fail;}if(dst->direction)dst->flags|=WDNP_GBT_FLAG_DIRECTION_IN;if(dst->bursts>=c->min_bursts&&dst->sessions>=c->min_sessions&&stable)dst->flags|=WDNP_GBT_FLAG_ELIGIBLE;else dst->flags&=~WDNP_GBT_FLAG_ELIGIBLE;if(!dst->depth)newroots[dst->root_slot]=(uint32_t)(i+1);}
/* Rebuild trie children and suffix links after stable node reindexing. */
for(i=1;i<=selected_n;i++){wdnp_gbt_node*dst=&newnodes[i];if(!dst->depth){dst->suffix_link=0;continue;}size_t parent=find_compact_node(newnodes,i,dst->root_slot,dst->edge,dst->depth-1);if(!parent){for(size_t z=1;z<=i;z++){free(newnodes[z].gap_values);free(newnodes[z].gap_counts);}free(newnodes);free(newroots);goto fail;}newnodes[parent].children[dst->edge[dst->depth-1]]=(uint32_t)i;{uint16_t suffix_root=(uint16_t)(dst->root_slot-(dst->root_slot%WDNP_GBT_SIZE_BUCKETS)+(dst->edge[0]%WDNP_GBT_SIZE_BUCKETS));size_t suffix=find_compact_node(newnodes,i,suffix_root,dst->edge+1,dst->depth-1);if(!suffix){for(size_t z=1;z<=i;z++){free(newnodes[z].gap_values);free(newnodes[z].gap_counts);}free(newnodes);free(newroots);goto fail;}dst->suffix_link=(uint32_t)suffix;}}
for(i=0;i<out->node_count;i++){free(out->nodes[i].gap_values);free(out->nodes[i].gap_counts);}free(out->nodes);free(out->roots);out->nodes=newnodes;out->roots=newroots;out->node_count=selected_n?selected_n+1:2;out->node_capacity=out->node_count;free(out->index_slots);out->index_slots=NULL;out->index_capacity=0;}
out->training_block_count=blocks;free(all);free(keep);free(selected);return 1;
fail:free(all);free(order);free(selected);free(keep);wdnp_gbt_free_database(out);return 0;}
void wdnp_gbt_free_database(wdnp_gbt_database*d){size_t i;if(!d)return;for(i=0;i<d->node_count;i++){free(d->nodes?d->nodes[i].gap_values:NULL);free(d->nodes?d->nodes[i].gap_counts:NULL);}free(d->nodes);free(d->roots);free(d->index_slots);memset(d,0,sizeof(*d));}


typedef struct { const wdnp_gbt_database *old_db, *new_db; wdnp_gbt_database *out; uint32_t decay; } gbt_merge_ctx;
static uint64_t gbt_decay_support(uint64_t value,uint32_t decay){if(!value||!decay)return 0;{uint64_t v=value*decay/1000u;return v?v:1u;}}
static int gbt_add_count(wdnp_gbt_node*n,uint64_t gap,uint64_t count){size_t i;if(!count)return 1;for(i=0;i<n->gap_len;i++)if(n->gap_values[i]==gap){if(UINT64_MAX-n->gap_counts[i]<count||UINT64_MAX-n->sample_count<count)return 0;n->gap_counts[i]+=count;n->sample_count+=count;return 1;}if(n->gap_len==n->gap_cap){size_t c=n->gap_cap?n->gap_cap*2:8;uint64_t*v,*k;if(c<n->gap_cap||c>SIZE_MAX/sizeof(uint64_t))return 0;v=(uint64_t*)realloc(n->gap_values,c*sizeof(uint64_t));if(!v)return 0;n->gap_values=v;k=(uint64_t*)realloc(n->gap_counts,c*sizeof(uint64_t));if(!k)return 0;n->gap_counts=k;n->gap_cap=c;}n->gap_values[n->gap_len]=gap;n->gap_counts[n->gap_len]=count;n->gap_len++;if(UINT64_MAX-n->sample_count<count)return 0;n->sample_count+=count;return 1;}
static size_t gbt_find_key(const wdnp_gbt_database*d,const wdnp_gbt_node*n){size_t i;for(i=1;i<d->node_count;i++)if(node_key_equal(&d->nodes[i],n->root_slot,n->edge,n->depth))return i;return 0;}
static size_t gbt_merge_node(gbt_merge_ctx*c,size_t oi,size_t ni){
 const wdnp_gbt_node*o=oi?&c->old_db->nodes[oi]:NULL,*n=ni?&c->new_db->nodes[ni]:NULL;
 const wdnp_gbt_node*t=o?o:n;wdnp_gbt_node*d;size_t idx,j,oc[384],nc[384];uint64_t old_samples=0,ob=0,os=0;uint32_t active=0;
 if(!t)return 0;if(c->out->node_count>=8193u)return 0;
 if(c->out->node_count==c->out->node_capacity){size_t cap=c->out->node_capacity?c->out->node_capacity*2:256;wdnp_gbt_node*p;if(cap>8193u)cap=8193u;p=(wdnp_gbt_node*)realloc(c->out->nodes,cap*sizeof(*p));if(!p)return 0;memset(p+c->out->node_capacity,0,(cap-c->out->node_capacity)*sizeof(*p));c->out->nodes=p;c->out->node_capacity=cap;}
 idx=c->out->node_count++;d=&c->out->nodes[idx];memset(d,0,sizeof(*d));d->root_slot=t->root_slot;d->depth=t->depth;d->direction=t->direction;if(t->depth)memcpy(d->edge,t->edge,t->depth*sizeof(uint16_t));
 if(o){for(j=0;j<o->gap_len;j++){uint64_t v=o->gap_counts[j]*c->decay/1000u;if(v&&!gbt_add_count(d,o->gap_values[j],v))return 0;}old_samples=d->sample_count;if(old_samples)active|=o->flags&(0xFu<<8);ob=gbt_decay_support(o->bursts,c->decay);os=gbt_decay_support(o->sessions,c->decay);}
 if(n){for(j=0;j<n->gap_len;j++)if(!gbt_add_count(d,n->gap_values[j],n->gap_counts[j]))return 0;active|=n->flags&(0xFu<<8);}
 d->bursts=ob+(n?n->bursts:0);if(d->bursts>d->sample_count)d->bursts=d->sample_count;
 d->sessions=os+(n?n->sessions:0);if(d->sessions>d->bursts)d->sessions=d->bursts;
 d->flags=t->flags&WDNP_GBT_FLAG_DIRECTION_IN;
 if(d->sample_count){int stable=summarize(d,c->out->max_cv_permille);if(stable<0)return 0;if(d->bursts>=c->out->min_bursts&&d->sessions>=c->out->min_sessions&&stable)d->flags|=WDNP_GBT_FLAG_ELIGIBLE|active;}
 for(j=0;j<384;j++){oc[j]=o?o->children[j]:0;nc[j]=n?n->children[j]:0;}
 if(!d->depth)c->out->roots[d->root_slot]=(uint32_t)idx;
 for(j=0;j<384;j++){size_t child=gbt_merge_node(c,oc[j],nc[j]);if((oc[j]||nc[j])&&!child)return 0;d=&c->out->nodes[idx];d->children[j]=(uint32_t)child;}
 return idx;
}

static int gbt_prune_merged(wdnp_gbt_database *db)
{
 size_t i,k,n=0,*order=NULL,*selected=NULL;unsigned char *keep=NULL;
 wdnp_gbt_node *newnodes=NULL;uint32_t *newroots=NULL;
 keep=(unsigned char*)calloc(db->node_count,1);if(!keep)return 0;
 for(unsigned dir=0;dir<2;dir++){
  size_t count=0;
  for(i=1;i<db->node_count;i++)if(db->nodes[i].direction==dir&&db->nodes[i].sample_count)count++;
  order=(size_t*)malloc((count?count:1)*sizeof(size_t));if(!order)goto fail;
  k=0;for(i=1;i<db->node_count;i++)if(db->nodes[i].direction==dir&&db->nodes[i].sample_count)order[k++]=i;
  if(!sort_indices(order,count,db,1))goto fail;
  if(count>WDNP_GBT_MAX_NODES_PER_DIRECTION)count=WDNP_GBT_MAX_NODES_PER_DIRECTION;
  for(i=0;i<count;i++)keep[order[i]]=1;
  free(order);order=NULL;
 }
 for(i=1;i<db->node_count;i++)if(keep[i]&&db->nodes[i].depth){
  wdnp_gbt_node *node=&db->nodes[i];
  size_t parent=find_node(db,node->root_slot,node->edge,node->depth-1,0,node->direction);
  if(!parent||!keep[parent])goto fail;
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
  dst->suffix_link=0;memset(dst->children,0,sizeof(dst->children));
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
   newnodes[parent].children[dst->edge[dst->depth-1]]=(uint32_t)i;
   dst->suffix_link=(uint32_t)suffix;
  }
 }
 for(i=0;i<db->node_count;i++){free(db->nodes[i].gap_values);free(db->nodes[i].gap_counts);}
 free(db->nodes);free(db->roots);free(db->index_slots);
 db->nodes=newnodes;db->roots=newroots;db->node_count=db->node_capacity=n+1u;
 db->index_slots=NULL;db->index_capacity=0;
 free(keep);free(selected);return 1;
fail:
 if(newnodes){for(i=0;i<=n;i++){free(newnodes[i].gap_values);free(newnodes[i].gap_counts);}}
 free(newnodes);free(newroots);free(order);free(selected);free(keep);return 0;
}

int wdnp_gbt_merge_databases(const wdnp_gbt_database*old_db,const wdnp_gbt_database*new_db,uint32_t decay,wdnp_gbt_database*out){
 gbt_merge_ctx c;size_t slot,i;if(!old_db||!new_db||!out||decay>1000u||old_db->gap_split_us!=new_db->gap_split_us||old_db->min_bursts!=new_db->min_bursts||old_db->min_sessions!=new_db->min_sessions||old_db->max_cv_permille!=new_db->max_cv_permille)return 0;
 memset(out,0,sizeof(*out));out->gap_split_us=old_db->gap_split_us;out->min_bursts=old_db->min_bursts;out->min_sessions=old_db->min_sessions;out->max_cv_permille=old_db->max_cv_permille;
 out->roots=(uint32_t*)calloc(WDNP_GBT_ROOT_COUNT,sizeof(uint32_t));out->nodes=(wdnp_gbt_node*)calloc(256,sizeof(wdnp_gbt_node));if(!out->roots||!out->nodes)goto fail;out->node_capacity=256;out->node_count=1;c.old_db=old_db;c.new_db=new_db;c.out=out;c.decay=decay;
 for(slot=0;slot<WDNP_GBT_ROOT_COUNT;slot++){size_t x=gbt_merge_node(&c,old_db->roots[slot],new_db->roots[slot]);if((old_db->roots[slot]||new_db->roots[slot])&&!x)goto fail;out->roots[slot]=(uint32_t)x;}
 for(i=1;i<out->node_count;i++){wdnp_gbt_node*d=&out->nodes[i];if(!d->depth){d->suffix_link=0;continue;}{size_t parent=find_compact_node(out->nodes,i+1,d->root_slot,d->edge,d->depth-1);uint16_t sr=(uint16_t)(d->root_slot-(d->root_slot%WDNP_GBT_SIZE_BUCKETS)+(d->edge[0]%WDNP_GBT_SIZE_BUCKETS));size_t suffix=find_compact_node(out->nodes,i+1,sr,d->edge+1,d->depth-1);if(!parent||!suffix)goto fail;out->nodes[parent].children[d->edge[d->depth-1]]=(uint32_t)i;d->suffix_link=(uint32_t)suffix;}}
 out->training_block_count=old_db->training_block_count+new_db->training_block_count;if(!gbt_prune_merged(out))goto fail;return 1;
fail:wdnp_gbt_free_database(out);return 0;
}

