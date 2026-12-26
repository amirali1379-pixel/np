#include "windivert_np_gamebubble_trainer_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
 wdnp_gbt_database a,b,m;unsigned long decay;
 memset(&a,0,sizeof(a));memset(&b,0,sizeof(b));memset(&m,0,sizeof(m));
 if(argc==3&&!strcmp(argv[1],"load-save")){
  if(!wdnp_gbt_load_database(argv[2],&a))return 10;
  if(!wdnp_gbt_save_database(&a,argv[2])){wdnp_gbt_free_database(&a);return 11;}
  wdnp_gbt_free_database(&a);return 0;
 }
 if(argc==4&&!strcmp(argv[1],"build-save")){
  wdnp_gbt_config cfg={200000,1,1,500,NULL,NULL};
  if(!wdnp_gbt_build_database((const char *const *)&argv[3],(size_t)(argc-3),&cfg,&a))return 12;
  if(!wdnp_gbt_save_database(&a,argv[2])){wdnp_gbt_free_database(&a);return 13;}
  wdnp_gbt_free_database(&a);return 0;
 }
 if(argc==5&&!strcmp(argv[1],"merge")){
  char *end=NULL;decay=strtoul(argv[4],&end,10);if(!end||*end||decay>1000)return 14;
  if(!wdnp_gbt_load_database(argv[2],&a))return 15;
  if(!wdnp_gbt_load_database(argv[3],&b)){wdnp_gbt_free_database(&a);return 16;}
  if(!wdnp_gbt_merge_databases(&a,&b,(uint32_t)decay,&m)){
   wdnp_gbt_free_database(&a);wdnp_gbt_free_database(&b);return 17;
  }
  if(!wdnp_gbt_save_database(&m,argv[2])){wdnp_gbt_free_database(&a);wdnp_gbt_free_database(&b);wdnp_gbt_free_database(&m);return 18;}
  wdnp_gbt_free_database(&a);wdnp_gbt_free_database(&b);wdnp_gbt_free_database(&m);return 0;
 }
 if(argc==4&&!strcmp(argv[1],"duplicate")){
  if(!wdnp_gbt_load_database(argv[2],&a))return 19;
  if(!wdnp_gbt_load_database(argv[3],&b)){wdnp_gbt_free_database(&a);return 20;}
  {int accepted=wdnp_gbt_merge_databases(&a,&b,900,&m);wdnp_gbt_free_database(&a);wdnp_gbt_free_database(&b);if(accepted){wdnp_gbt_free_database(&m);return 21;} }
  return 0;
 }
 return 2;
}