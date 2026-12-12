// Every value in this module is invented for the public showcase. No production reads.
export function fixtures() {
  const today = new Date().toLocaleDateString('en-CA', { timeZone: 'America/New_York' });
  const plus = (n) => { const d = new Date(`${today}T12:00:00Z`); d.setUTCDate(d.getUTCDate()+n); return d.toISOString().slice(0,10); };
  const now = new Date().toISOString(), month = today.slice(0,7), monthDay = Number(today.slice(8));
  const at = (day,hour=18) => `${day}T${hour}:00:00Z`;
  const months = Array.from({length:5},(_,i)=>{const d=new Date(`${month}-15T12:00:00Z`);d.setUTCMonth(d.getUTCMonth()-4+i);return {month:d.toISOString().slice(0,7),netSales:[82500,90300,86400,94700,31250][i],days:i===4?monthDay:30,missingDays:0,closedDays:0,complete:i<4}});
  const summary = { ready:true, generatedAt:now, feedWarning:null, toast:{businessDate:today,retrievedAt:now,netSales:1234.56,orders:40},
    month:{start:`${month}-01`,through:today,netSales:31250,orders:1000,complete:true,asOf:now}, forecasts:[],
    forecastToday:{businessDate:today,source:'same_weekdays',basis:'Illustrative same-weekday baseline',mid:3800,low:2900,high:4600,weatherApplied:false},
    morning:{businessDate:today,yesterday:{businessDate:plus(-1),netSales:3450,orders:104,lastWeekDate:plus(-8),lastWeekNetSales:3300,usualNetSales:3250},
      hourlyShape:Array.from({length:13},(_,i)=>({hour:i+10,share:[.015,.06,.10,.08,.05,.04,.06,.12,.16,.14,.09,.055,.03][i]})),
      monthPace:{month,completedDays:monthDay-1,completedNetSales:30015.44,completedMissing:[],prior4wkNetSales:28200,prior4wkMissing:[],lastMonth:months[3].month,lastMonthNetSales:94700,lastMonthComplete:true,projectedNetSales:102000},
      months, weather:{issuedAt:now,highF:64,lowF:48,maxRainPct:15,rainPeakHour:15,note:'Illustrative weather; not a live forecast.',hours:Array.from({length:13},(_,i)=>({hour:i+10,tempF:58,rainPct:10}))}}};
  function ticket(id,number,day,big=false,pending=false) { return {id:id.toString(16).padStart(24,'0'),number:String(number),scheduledAt:at(day),status:pending?'NEEDS_APPROVAL':'FUTURE',subtotal:big?210:50,tax:big?16.8:4,total:big?226.8:54,itemCount:big?14:5,itemsTruncated:false,
    items:big?[{name:'Large Cheese Pizza',quantity:10,price:160,modifiers:[{name:'Cut into 8 slices',quantity:1,price:0}]},{name:'Wings',quantity:4,price:50,modifiers:[{name:'Medium sauce',quantity:1,price:0},{name:'Blue cheese',quantity:1,price:0}]}]:[{name:'Baked Ziti',quantity:2,price:32,modifiers:[]},{name:'Garlic Knots',quantity:3,price:18,modifiers:[]}]}; }
  const days=Array.from({length:8},(_,i)=>({day:plus(i),today:i===0,orders:i===0?1:i===1?2:0,observedOrders:0,bookedValue:i===0?54:i===1?280.8:0,pending:i===2?1:0,complete:true,freshAt:now,ordersOmitted:0,
    orderList:i===0?[ticket(1,410,plus(i))]:i===1?[ticket(2,412,plus(i),true),ticket(3,413,plus(i))]:i===2?[ticket(4,414,plus(i),false,true)]:[]}));
  return {summary,upcoming:{ready:true,scanning:false,rangeStart:today,rangeEnd:plus(7),lastScan:now,days},
    events:{ready:true,retrievedAt:now,events:[{date:today,text:'Demo: neighborhood game-day gathering'},{date:plus(1),text:'Demo: community fundraiser'},{date:plus(4),text:'Demo: trivia night'},{date:plus(8),text:'Demo: holiday team gathering'}]},
    ezcater:{enabled:true,retrievedAt:now,orders:[{id:'demo-ez-001',number:'DEMO-801',status:'accepted',lastEvent:'accepted',eventAt:at(plus(1),19),handoffAt:at(plus(1),18),headcount:25,orderType:'Delivery',subtotal:375,tax:30,tip:25,total:440,fees:[{name:'Delivery',amount:10}],items:[{name:'Pasta catering tray',quantity:2,total:250,customizations:[{name:'Marinara sauce',quantity:1}]},{name:'Garden salad tray',quantity:1,total:125,customizations:[]}]}]}};
}
