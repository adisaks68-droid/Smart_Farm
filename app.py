import os, time, hmac, threading, copy
from flask import Flask, request, jsonify, render_template, Response
app = Flask(__name__)
app.config['MAX_CONTENT_LENGTH'] = 16384
TOKEN=os.environ.get('API_TOKEN','')
PASSWORD=os.environ.get('DASHBOARD_PASSWORD','')
lock=threading.Lock()
state=None
seen=0
intents={}
issued={}
logs=[[],[],[]]
full_count=0
full_at=0

def equal(a,b):
    return bool(b) and hmac.compare_digest(a.encode(),b.encode())
def browser_auth():
    a=request.authorization
    return a and equal(a.username or '', 'admin') and equal(a.password or '',PASSWORD)
@app.before_request
def auth():
    if request.path in ('/health','/api/node/sync'): return
    if not browser_auth(): return Response('Login required',401,{'WWW-Authenticate':'Basic realm="Smart Farm", charset="UTF-8"'})
@app.after_request
def headers(r):
    r.headers['Cache-Control']='no-store'
    r.headers['X-Content-Type-Options']='nosniff'
    r.headers['X-Frame-Options']='DENY'
    return r
@app.get('/health')
def health(): return 'ok'
@app.get('/')
def home(): return render_template('index.html')
def fresh(): return state is not None and time.monotonic()-seen<7

def safe(s,i):
    d=s['d'][i]
    return d['online'] and d['mode']==2 and (i!=0 or (s['level']==0 and not s['levelSim'] and not d['flags']&14))
def uint(x): return type(x) is int and 0<=x<=4294967295
@app.post('/api/node/sync')
def sync():
    global state,seen,full_count,full_at
    if not equal(request.headers.get('Authorization',''), 'Bearer '+TOKEN if TOKEN else ''): return jsonify(error='unauthorized'),401
    s=request.get_json(silent=True)
    try:
        assert s['node']=='NODE_C' and uint(s['session']) and s['session']>0
        assert len(s['d'])==3 and s['level'] in (-1,0,1)
        for i,d in enumerate(s['d']):
            assert d['id']==i and uint(d['epoch']) and uint(d['lastCommand']) and d['mode'] in range(5) and uint(d['flags'])
            assert all(type(d[k]) is bool for k in ('online','pending','open'))
        assert type(s['levelSim']) is bool
    except (AssertionError,KeyError,TypeError,IndexError): return jsonify(error='invalid state'),400
    with lock:
        now=time.monotonic()
        if not fresh() or state['session']!=s['session']:
            intents.clear(); issued.clear()
        if s['level']==1 and (state is None or state['level']!=1):
            full_count+=1; full_at=now
        state=s; seen=now
        commands=[]
        for i,d in enumerate(s['d']):
            intent=intents.get(i)
            if not intent: continue
            if d['mode']!=2 or intent['epoch']!=d['epoch'] or intent['session']!=s['session']:
                intents.pop(i,None); continue
            if intent['open'] and not safe(s,i): intent['open']=False
            if intent['open'] and now-intent['created']>15 and not d['open']:
                intent['open']=False
            if not intent['open'] and not d['open'] and not d['pending'] and intent.get('sent',False):
                intents.pop(i,None); continue
            key=(s['session'],i,d['epoch'])
            number=max(issued.get(key,0),d['lastCommand'])+1
            if number>4294967295: continue
            issued[key]=number; intent['sent']=True
            commands.append(dict(id=i,session=s['session'],epoch=d['epoch'],number=number,expires=int(time.time())+8,action='OPEN' if intent['open'] else 'CLOSE'))
        return jsonify(commands=commands)
@app.get('/api/state')
def get_state():
    with lock:
        if not fresh(): return jsonify(connected=False)
        s=copy.deepcopy(state); now=time.monotonic()
        s.update(connected=True,cloud=True,airOK=False,rule=0,start=0,stop=0,fullCount=full_count,fullAge=int(now-full_at) if full_at else 0)
        s['levelAge']=max(0,s.get('levelAge',0)//1000)
        for i,d in enumerate(s['d']):
            d['age']=max(0,d.get('age',0)//1000)
            d['log']=[[int(now-t),kind,0,0] for t,kind in logs[i]]
        return jsonify(s)
@app.post('/api/action')
def action():
    if request.headers.get('X-Farm-Control')!='1': return jsonify(error='forbidden'),403
    try:
        i=int(request.form['id']); epoch=int(request.form['epoch']); session=int(request.form['session']); a=request.form['action']
    except (KeyError,ValueError): return jsonify(error='invalid'),400
    if i not in range(3) or a not in ('on','off'): return jsonify(error='unsupported'),400
    with lock:
        if not fresh(): return jsonify(error='offline'),409
        d=state['d'][i]
        if session!=state['session'] or epoch!=d['epoch'] or d['mode']!=2 or (a=='on' and (not safe(state,i) or d['pending'])): return jsonify(error='blocked'),409
        intents[i]=dict(open=a=='on',epoch=epoch,session=session,created=time.monotonic())
        logs[i].insert(0,(time.monotonic(),2 if a=='on' else 3)); del logs[i][5:]
        return jsonify(accepted=True),202
