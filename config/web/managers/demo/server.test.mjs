import assert from 'node:assert/strict';
import test from 'node:test';
import {createDemoServer} from './server.mjs';
test('isolated showcase serves all capabilities with screenshot redaction and synthetic data',async()=>{
 const server=createDemoServer();await new Promise(resolve=>server.listen(0,'127.0.0.1',resolve));const base=`http://127.0.0.1:${server.address().port}`;
 try{
  for(const route of ['/','/tony','/style.css','/morning.js','/upcoming.js','/ezcater.js','/events.js','/demo/privacy.css','/assets/gallas-logo.png'])assert.equal((await fetch(base+route)).status,200,route);
  const html=await(await fetch(base+'/?redact=1')).text();assert.match(html,/demo-redacted/);assert.match(html,/DEMO ONLY/);assert.match(html,/demo\/privacy.css/);
  const css=await(await fetch(base+'/demo/privacy.css')).text();assert.match(css,/blur\(9px\)/);for(const id of ['todaySales','net','orders','avg','month','yNet'])assert.ok(css.includes('#'+id));
  const data=await(await fetch(base+'/api/summary')).json();assert.equal(data.toast.netSales,1234.56);assert.ok(data.morning.months.length>=2);assert.ok(data.morning.hourlyShape.length>0);assert.ok(data.forecastToday.mid);
  const booked=await(await fetch(base+'/api/upcoming')).json();assert.equal(booked.days.length,8);assert.ok(booked.days[1].orderList[0].items[0].modifiers.length);
  const ez=await(await fetch(base+'/api/ezcater')).json();assert.equal(ez.orders[0].number,'DEMO-801');
  const events=await(await fetch(base+'/api/events')).json();assert.ok(events.events.every(e=>e.text.startsWith('Demo:')));
  const chat=await(await fetch(base+'/api/tony',{method:'POST',body:'demo'})).json();assert.match(chat.answer,/Demo response/);
  assert.equal((await fetch(base+'/.env')).status,404);assert.equal((await fetch(base+'/server.js')).status,404);assert.equal((await fetch(base+'/webhooks/ezcater',{method:'POST'})).status,405);
 }finally{server.closeAllConnections();await new Promise(resolve=>server.close(resolve))}
});
