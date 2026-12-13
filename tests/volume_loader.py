#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check volume-listener initialization with an ODM-only primary module."""
import argparse
import hashlib
import json
import resource
import subprocess
from pathlib import Path
resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
p=argparse.ArgumentParser();p.add_argument('output',type=Path)
p.add_argument('--source',type=Path,default=Path(__file__).resolve().parents[1])
p.add_argument('--baseline',action='store_true');a=p.parse_args();a.output.mkdir(parents=True,exist_ok=False)
f=a.source/'post_proc/volume_listener.c';before=hashlib.sha256(f.read_bytes()).hexdigest();s=f.read_text()
start=s.index('static void init_once()');body=s[start:s.index('\nstatic int lib_init()',start)]
prefix=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#define ALOGD(...) ((void)0)
#define ALOGV(...) ((void)0)
#define ALOGE(...) ((void)0)
#define AUDIO_HARDWARE_MODULE_ID "audio"
#define PRIMARY_HAL_PATH "/vendor/lib/hw/audio.primary.msmnile.so"
#define R_OK 4
#define RTLD_NOW 2
#define AHAL_GAIN_DEPENDENT_INTERFACE_FUNCTION "audio_hw_send_gain_dep_calibration"
#define AHAL_GAIN_GET_MAPPING_TABLE "audio_hw_get_gain_level_mapping"
#define MAX_VOLUME_CAL_STEPS 15
#define PROPERTY_VALUE_MAX 92
struct amp_db_and_gain_table { float amp,db;uint32_t level; };
struct hw_module_t { void *dso; };
static int handle, loader_calls, symbol_calls, table_calls, gain_calls;
static int mode, table_size=3;
static struct hw_module_t module={&handle};
static bool initialized,dumping_enabled,headset_cal_enabled;
static int init_status,total_volume_cal_step=5,vol_effect_list;
static pthread_mutex_t vol_listner_init_lock;
static struct amp_db_and_gain_table volume_curve_gain_mapping_table[15];
static bool (*send_gain_dep_cal)(int);
static int (*get_custom_gain_table)(struct amp_db_and_gain_table*,int);
static bool gain(int n) { assert(n==2);++gain_calls;return true; }
static int table(struct amp_db_and_gain_table *t,int n) {
 assert(n==15);++table_calls;for(int i=0;i<3;++i)t[i].level=i;return table_size;
}
static int hw_get_module_by_class(const char *id,const char *instance,const struct hw_module_t **m) {
 assert(!strcmp(id,"audio") && !strcmp(instance,"primary"));++loader_calls;
 if(mode==1)return -2;*m=&module;return 0;
}
static int access(const char *p,int flags) { assert(!strcmp(p,PRIMARY_HAL_PATH)&&flags==R_OK);return -1; }
static void *dlopen(const char *p,int flags) { (void)p;(void)flags;assert(0);return NULL; }
static void *dlsym(void *h,const char *name) {
 assert(h==&handle);++symbol_calls;
 if(!strcmp(name,AHAL_GAIN_DEPENDENT_INTERFACE_FUNCTION))return mode==2?NULL:(void*)gain;
 assert(!strcmp(name,AHAL_GAIN_GET_MAPPING_TABLE));return mode==3?NULL:(void*)table;
}
static int property_get(const char *p,char *v,const char *def) { (void)p;strcpy(v,def);return 1; }
static bool property_get_bool(const char *p,bool def) { (void)p;return def; }
static void list_init(int *l) { *l=1; }
'''
main=r'''
int main(int argc,char **argv) {
 assert(argc==2);mode=atoi(argv[1]);if(mode==4)table_size=0;if(mode==5)table_size=16;
 init_once();assert(initialized && init_status==0 && vol_effect_list==1);
 assert(loader_calls==1);assert(symbol_calls==(mode==1?0:2));
 assert((send_gain_dep_cal!=NULL)==(mode!=1 && mode!=2));
 assert((get_custom_gain_table!=NULL)==(mode!=1 && mode!=3));
 assert(table_calls==(mode!=1 && mode!=3));
 if(send_gain_dep_cal)assert(send_gain_dep_cal(2) && gain_calls==1);
 assert(total_volume_cal_step==((mode==0||mode==2)?3:5));
 int calls=loader_calls;init_once();assert(loader_calls==calls);
 pthread_mutex_destroy(&vol_listner_init_lock);return 0;
}
'''
variants={'positive':body}
if not a.baseline:
 for name,old,new in [('module-instance','"primary", &module','"secondary", &module'),('dso','module->dso','NULL'),('load-status','if (ret == 0)','if (ret != 0)')]:
  assert old in body;variants[name]=body.replace(old,new)
results={}
for name,variant in variants.items():
 c=a.output/(name+'.c');c.write_text(prefix+variant+main);exe=c.with_suffix('')
 r=subprocess.run(['clang','-g','-O1','-Wall','-Wextra','-Werror','-Wno-unused-function','-pthread','-fsanitize=address,undefined','-fno-sanitize-recover=all',str(c),'-o',str(exe)],capture_output=True)
 (a.output/(name+'.build.log')).write_bytes(r.stdout+r.stderr);assert r.returncode==0,r.stderr.decode()
 statuses=[]
 for mode in range(6) if name=='positive' else [0]:
  r=subprocess.run([str(exe.resolve()),str(mode)],capture_output=True);statuses.append(r.returncode)
  (a.output/(name+f'-{mode}.log')).write_bytes(r.stdout+r.stderr)
 results[name]=statuses
 if not a.baseline:assert all(x==0 for x in statuses) if name=='positive' else all(x!=0 for x in statuses),(name,statuses)
assert before==hashlib.sha256(f.read_bytes()).hexdigest()
(a.output/'results.json').write_text(json.dumps({'cases':results,'sha256':before},indent=2)+'\n');print(results)
