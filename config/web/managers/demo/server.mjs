import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import {fileURLToPath} from 'node:url';
import {fixtures} from './fixtures.mjs';
const root=path.resolve(path.dirname(fileURLToPath(import.meta.url)),'..');
const staticFiles=new Map([['/','index.html'],['/tony','tony.html'],...['app.js','tony.js','style.css','upcoming.js','morning.js','events.js','ezcater.js'].map(n=>['/'+n,n]),...['gallas-logo.png','gallas-buffalo.png','gallas-table.jpg'].map(n=>['/assets/'+n,'assets/'+n])]);
const types={'.html':'text/html; charset=utf-8','.js':'text/javascript; charset=utf-8','.css':'text/css; charset=utf-8','.png':'image/png','.jpg':'image/jpeg'};
export function createDemoServer(){const data=fixtures();return http.createServer((q,r)=>{
 const u=new URL(q.url,'http://localhost'),headers={'Cache-Control':'no-store','X-Content-Type-Options':'nosniff'};
 const json=(code,value)=>{r.writeHead(code,{...headers,'Content-Type':'application/json'});r.end(JSON.stringify(value))};
 if(q.method==='GET'&&u.pathname==='/api/me')return json(200,{user:'Demo'});
 const api={'/api/summary':data.summary,'/api/upcoming':data.upcoming,'/api/events':data.events,'/api/ezcater':data.ezcater};
 if(q.method==='GET'&&api[u.pathname])return json(200,api[u.pathname]);
 if(q.method==='POST'&&u.pathname==='/api/tony'){q.resume();return json(200,{answer:'Demo response: open a scheduled order to see its quantities, modifiers and totals. The dashboard reads sales and bookings directly; only a real Ask Tony conversation would use AI. This example does not contact any AI service.'})}
 if(u.pathname==='/logout'){r.writeHead(302,{Location:'/?redact=1'});return r.end()}
 if(q.method!=='GET'&&q.method!=='HEAD')return json(405,{error:'Demo is read-only, apart from the canned chat response.'});
 const file=u.pathname==='/demo/privacy.css'?path.join(root,'demo/privacy.css'):staticFiles.has(u.pathname)?path.join(root,'public',staticFiles.get(u.pathname)):null;
 if(!file)return json(404,{error:'Not found'});
 let body=fs.readFileSync(file);
 if(file.endsWith('.html')){let html=body.toString();html=html.replace('</head>','<link rel="stylesheet" href="/demo/privacy.css"></head>');html=html.replace(/<body([^>]*)>/,(_,attrs)=>{const redact=u.searchParams.get('redact')!=='0';let a=attrs.replace(/class="([^"]*)"/,`class="$1${redact?' demo-redacted':''}"`);if(!a.includes('class='))a+=` class="${redact?'demo-redacted':''}"`;return `<body${a}><div class="demo-banner"><strong>DEMO ONLY</strong> · Synthetic sales, orders, events &amp; chat${redact?' · Sales figures blurred':''}</div>`});html=html.replaceAll('href="/tony','href="/tony');body=Buffer.from(html)}
 r.writeHead(200,{...headers,'Content-Type':types[path.extname(file)]||'application/octet-stream'});r.end(q.method==='HEAD'?undefined:body)
})}
if(process.argv[1]&&path.resolve(process.argv[1])===fileURLToPath(import.meta.url)){const port=Number(process.env.DEMO_PORT||3040);createDemoServer().listen(port,'127.0.0.1',()=>console.log(`Isolated synthetic demo: http://127.0.0.1:${port}/?redact=1`))}
