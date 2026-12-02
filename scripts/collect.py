#!/usr/bin/env python3
import sys, re, json, glob, os
W = sys.argv[1]
R = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'reports', 'W' + W)
out = {'W': int(W)}
def rd(p):
    try: return open(p).read()
    except Exception: return ''
# ---- HLS
import xml.etree.ElementTree as ET
xm = [R + '/hls/csynth.xml'] if os.path.exists(R + '/hls/csynth.xml') else glob.glob(R + '/hls/lup_accel_csynth.xml')
if xm:
    try:
        t = ET.parse(xm[0]).getroot()
        g = lambda path: (t.findtext(path) or '').strip()
        out['hls'] = {
          'DSP': g('AreaEstimates/Resources/DSP'), 'LUT': g('AreaEstimates/Resources/LUT'),
          'FF': g('AreaEstimates/Resources/FF'), 'BRAM_18K': g('AreaEstimates/Resources/BRAM_18K'),
          'clk_est_ns': g('PerformanceEstimates/SummaryOfTimingAnalysis/EstimatedClockPeriod'),
          'lat_min': g('PerformanceEstimates/SummaryOfOverallLatency/Best-caseLatency'),
          'lat_max': g('PerformanceEstimates/SummaryOfOverallLatency/Worst-caseLatency')}
    except Exception as e: out['hls_err'] = str(e)
def rows(txt):
    for l in txt.splitlines():
        if l.startswith('|'): yield [c.strip() for c in l.strip().strip('|').split('|')]
def num(x):
    try: return float(x)
    except Exception: return None
# ---- utilization
V = R + '/vivado/'
hier = rd(V + 'util_hier.rpt'); hdr = None; util = {}
for r in rows(hier):
    if r[0] == 'Instance': hdr = r; continue
    if hdr and len(r) == len(hdr):
        nm = r[0].strip()
        d = dict(zip(hdr, r))
        if nm.startswith('lup_accel_0') and 'lup_accel_0' not in util or nm == 'design_1_wrapper' and 'top' not in util:
            key = 'lup_accel_0' if nm.startswith('lup_accel_0') else 'top'
            b36 = num(d.get('RAMB36')) or 0; b18 = num(d.get('RAMB18')) or 0
            util[key] = {'LUT': num(d.get('Total LUTs')), 'FF': num(d.get('FFs')), 'DSP': num(d.get('DSP Blocks')),
                         'RAMB36': b36, 'RAMB18': b18, 'BRAM18_eq': 2 * b36 + b18}
out['util'] = util
tot = {}
for r in rows(rd(V + 'util.rpt')):
    if r[0].startswith(('Slice LUTs', 'LUT as Logic')) and 'LUT' not in tot: tot['LUT'] = num(r[1])
    elif r[0].startswith(('Slice Registers', 'Register as Flip')) and 'FF' not in tot: tot['FF'] = num(r[1])
    elif r[0].startswith('DSPs'): tot['DSP'] = num(r[1])
    elif r[0].startswith('Block RAM Tile'): tot['BRAM_tiles'] = num(r[1])
    elif r[0].startswith('RAMB36/FIFO'): tot['RAMB36'] = num(r[1])
    elif r[0].startswith('RAMB18'): tot['RAMB18'] = num(r[1])
out['util_total'] = tot
# ---- timing
tm = rd(V + 'timing.rpt')
m = re.search(r'WNS\(ns\)\s+TNS\(ns\).*?\n\s*-+.*?\n\s*(\S+)\s+(\S+)\s+\S+\s+\S+\s+(\S+)\s+(\S+)', tm, re.S)
if m: out['timing'] = {'WNS': float(m.group(1)), 'TNS': float(m.group(2)), 'WHS': float(m.group(3)), 'THS': float(m.group(4))}
# ---- power
pw = {}
for r in rows(rd(V + 'power.rpt')):
    k = r[0]
    if k.startswith('Total On-Chip Power'): pw['total_W'] = num(r[1])
    elif k.startswith('Dynamic (W)'): pw['dynamic_W'] = num(r[1])
    elif k.startswith('Device Static'): pw['static_W'] = num(r[1])
for r in rows(rd(V + 'power_hier.rpt')):
    if len(r) >= 2 and r[0].startswith('lup_accel_0') and 'lup_accel_0_dyn_W' not in pw: pw['lup_accel_0_dyn_W'] = num(r[1])
    if len(r) >= 2 and r[0].startswith('processing_system7_0') and 'ps7_W' not in pw: pw['ps7_W'] = num(r[1])
out['power'] = pw
try: out['cosim'] = json.load(open(R + '/summary.json')).get('cosim', out.get('cosim'))
except Exception: pass
if out.get('cosim') is None: out.pop('cosim', None)
json.dump(out, open(R + '/summary.json', 'w'), indent=2)
print('W%s: HLS %s | impl lup %s | total %s | timing %s | power %s' % (W, out.get('hls'), util.get('lup_accel_0'), tot, out.get('timing'), pw))
