import sys, re, json, glob, os
W = sys.argv[1]
R = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'reports', 'W' + W)
c = {}
for f in glob.glob(R + '/cosim/*cosim.rpt'):
    t = open(f).read()
    c['rpt'] = os.path.basename(f)
    c['status'] = 'PASS' if re.search(r'\bPass\b', t, re.I) and not re.search(r'\bFail', t, re.I) else ('FAIL' if re.search(r'\bFail', t, re.I) else 'UNKNOWN')
    rows = [[x.strip() for x in l.strip().strip('|').split('|')] for l in t.splitlines() if l.startswith('|')]
    for r in rows:
        if len(r) >= 8 and r[0].lower() in ('verilog', 'vhdl', 'systemc'):
            c['rtl'] = r[0]; c['latency'] = dict(zip(('min', 'avg', 'max'), r[2:5])); c['interval'] = dict(zip(('min', 'avg', 'max'), r[5:8]))
    break
p = R + '/summary.json'
d = json.load(open(p)) if os.path.exists(p) else {'W': int(W)}
d['cosim'] = c
json.dump(d, open(p, 'w'), indent=2)
print('cosim W%s: %s' % (W, c))
