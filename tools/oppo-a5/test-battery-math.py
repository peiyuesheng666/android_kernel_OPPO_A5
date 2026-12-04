#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the actual A5 C conversions and every OEM OCV table knot on host."""
import argparse, hashlib, json, re, subprocess, tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[2]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--oem-dts-dir', type=Path, help='Optional original A5 4.19 DTS directory')
args = p.parse_args()
driver = (root/'drivers/power/supply/oppo_a5_pmi632.c').read_text()
tables = (root/'arch/arm64/boot/dts/qcom/oppo-a5-battery-profiles.dtsi').read_text()
def function(name):
    # Locate by function declaration rather than calls.
    start = re.search(r'static [^\n]+ '+name+r'\(', driver).start()
    a = driver.index('{', start); depth = 1; b = a+1
    while depth:
        depth += (driver[b]=='{') - (driver[b]=='}'); b += 1
    return driver[start:b]
def values(block, key):
    v = re.search(re.escape(key)+r'\s*=\s*(.*?);', block, re.S).group(1)
    return [int(x) for x in re.findall(r'(?<![a-zA-Z])\b[0-9]+\b', v)]
tests = []
for n, meta in enumerate(json.loads((root/'tools/oppo-a5/battery-profiles.json').read_text())):
    block = re.search(r'battery-'+re.escape(meta['profile'])+r' \{(.*?)\n\t\};', tables, re.S).group(1)
    temp = values(block, 'oppo,temperature-celsius')
    soc = values(block, 'oppo,soc-basis-points')
    ocv = values(block, 'oppo,ocv-microvolt')
    assert len(ocv)==len(temp)*len(soc)
    assert all(soc[i]>soc[i+1] for i in range(len(soc)-1))
    assert all(2500000<=v<=4700000 for v in ocv)
    assert all(ocv[j*len(temp)+c]>ocv[(j+1)*len(temp)+c] for j in range(len(soc)-1) for c in range(len(temp)))
    if args.oem_dts_dir:
        original = (args.oem_dts_dir/meta['source']).read_bytes()
        assert hashlib.sha256(original).hexdigest()==meta['sha256']
        b = re.search(r'qcom,pc-temp-v1-lut\s*\{(.*?)\n\t\};', original.decode(), re.S).group(1)
        assert values(b,'qcom,lut-col-legend')==temp
        assert values(b,'qcom,lut-row-legend')==soc
        assert [v*100 for v in values(b,'qcom,lut-data')]==ocv
    arr = lambda x: ','.join(map(str,x))
    tests.append(''+f"u32 t{n}[]={{{arr(temp)}}}, s{n}[]={{{arr(soc)}}}, v{n}[]={{{arr(ocv)}}};\n"
                 +f"q.profile=(struct a5_profile){{.temp=t{n},.soc=s{n},.ocv=v{n},.cols={len(temp)},.rows={len(soc)},.full_uah={meta['charge_full_design_uah']}}};\n"
                 +f"for(int r=0;r<q.profile.rows;r++) for(int c=0;c<q.profile.cols;c++) {{ q.temperature=t{n}[c]*10; assert(a5_soc_from_ocv(&q,v{n}[r*q.profile.cols+c])==s{n}[r]); checks++; }}")
header = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
typedef uint32_t u32; typedef uint16_t u16; typedef int16_t s16;
typedef uint64_t u64; typedef int64_t s64;
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
#define DIV_ROUND_CLOSEST(a,b) (((a)+(b)/2)/(b))
#define div_u64(a,b) ((a)/(b))
static inline s64 div_s64(s64 a, int32_t b) { return a/b; }
static inline s64 div64_s64(s64 a, s64 b) { return a/b; }
#define clamp_t(t,v,l,h) ((t)(v)<(t)(l)?(t)(l):((t)(v)>(t)(h)?(t)(h):(t)(v)))
#define UA_MS_PER_UAH 3600000LL
struct a5_profile { int cols, rows; u32 *temp,*soc,*ocv,full_uah; };
struct a5_qg { struct a5_profile profile; int temperature,sense_scale,learned_uah,capacity; s64 charge_uams; u64 fifo_ms, fifo_batches; };
"""
main = r"""
int main(void) {
  int checks=0, out; struct a5_qg q={.sense_scale=152588};
  assert(a5_current(&q,1000)==-152588);
  assert(a5_current(&q,(u16)-1000)==152588);
  assert(a5_voltage(20000)==3892740);
  assert(a5_temperature(628000,&out)==0 && out==250);
  assert(a5_temperature(972000,&out)==0 && out==0);
  assert(a5_temperature(1631000,&out)==0 && out==-400);
  assert(a5_temperature(1800000,&out)==-ERANGE);
  a5_integrate_fifo(&q, -5000000LL, 5, 128, 10);
  assert(q.charge_uams == -64000000000LL && q.fifo_ms==64000 && q.fifo_batches==1);
  a5_integrate_fifo(&q, 5000000LL, 5, 128, 10);
  assert(q.charge_uams==0 && q.fifo_ms==128000 && q.fifo_batches==2);
  q.profile.full_uah=4235000;
  q.charge_uams=14910588000000LL; a5_update_capacity(&q); assert(q.capacity==98);
  q.charge_uams=0; a5_update_capacity(&q); assert(q.capacity==0);
  q.charge_uams=a5_full_uams(&q); a5_update_capacity(&q); assert(q.capacity==100);
  q.charge_uams=-1; a5_update_capacity(&q); assert(q.capacity==0 && q.charge_uams==0);
  q.charge_uams=a5_full_uams(&q)+1; a5_update_capacity(&q); assert(q.capacity==100);
  assert((1000000LL * 3600000)/UA_MS_PER_UAH == 1000000);
""" + '\n'.join(tests) + 'printf("A5 battery math: %d OEM knots, conversion and thermal boundaries passed\\n",checks); return 0;}\n'
with tempfile.TemporaryDirectory(prefix='a5-battery-math-') as d:
    d=Path(d)
    (d/'test.c').write_text(header+'\n'+(root/'drivers/power/supply/oppo_a5_therm.h').read_text()+'\n'+
        '\n'.join(function(n) for n in ['a5_voltage','a5_current','a5_temperature','a5_soc_at_temp','a5_soc_from_ocv','a5_full_uams','a5_update_capacity','a5_integrate_fifo'])+'\n'+main)
    subprocess.run(['cc','-std=gnu11','-O2','-fsanitize=undefined','-o',str(d/'test'),str(d/'test.c')],check=True)
    subprocess.run([str(d/'test')],check=True)
