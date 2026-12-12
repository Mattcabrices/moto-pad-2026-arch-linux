# Galla's manager dashboard

Website source for the manager dashboard hosted on the Moto Pad, plus an isolated demo and screenshots. Credentials, authentication databases, private backend code, webhook secrets, and production sales/customer records are excluded.

## Run the demo

Requires Node.js 22 or newer; no dependency installation is needed.

```sh
cd config/web/managers
npm run demo
```

Open http://127.0.0.1:3040/?redact=1. Every demo value and order is invented. The demo makes no POS, catering, production, or AI requests; chat returns a canned response. Sales figures are blurred by default before screenshots are captured. This does not change the production UI.

## Capabilities

| Area | Features |
| --- | --- |
| Morning overview | Today's sales, forecast and range, weather, advance bookings, usual hourly sales pattern |
| Sales trends | Yesterday, month to date, pace, month projection, monthly chart, live sales/order/average metrics |
| Scheduled Toast orders | Date grouping, quantities and order value, expandable tickets with items, modifiers and totals |
| Catering | ezCater bookings in the date-sorted order list, with source labels, guest counts, line items and fees |
| Events | Upcoming events and an interactive calendar |
| Ask Tony | Separate chat page; only the production chat uses AI |
| Responsive layout | Desktop/tablet dashboard and a narrow mobile layout |

## Screenshot gallery

All screenshots show synthetic data. Sales panels are blurred; visible order totals belong to invented orders.

### Morning overview

![Morning overview with blurred sales](screenshots/01-morning.jpg)

### Monthly trends

![Monthly chart and blurred sales metrics](screenshots/02-monthly-trends.jpg)

### Full Toast ticket

![Expanded demo Toast order with quantities and modifiers](screenshots/03-toast-order.jpg)

### Catering ticket

![Expanded demo catering order with items and totals](screenshots/04-ezcater-order.jpg)

### Events calendar

![Events and selected calendar day](screenshots/05-events-calendar.jpg)

### Ask Tony

![Chat interface with a canned demo response](screenshots/06-tony-chat.jpg)

### Mobile

![Mobile overview with blurred sales](screenshots/07-mobile.jpg)

[Full dashboard screenshot](screenshots/00-dashboard-full.jpg)

## Production integration

The production request path is browser → Cloudflare Tunnel → Caddy/sign-in gate → tablet website → private loopback manager service. `server.js` serves the frontend and proxies the existing service; it does not include that service or provisioning scripts.

The `Remote-User` header is a trust boundary: the authenticating proxy must strip browser-supplied identity headers and set the trusted identity itself. Bind the Node service to loopback behind that proxy. The public catering webhook forwards requests to the private backend, which must verify the signature.

Configuration uses the environment variable names `PORT`, `DATA_FILE`, `TONY_PORT`, and `TONY_KEY`. Supply values privately; never add environment files, keys, runtime data, logs, or caches to Git. No production deployment is performed by the demo.

Sales and bookings use direct data connections without AI calls. Toast and catering sources remain distinct; catering totals are not added to Toast sales. Forecasts are estimates, and displayed snapshots do not establish payment status.

## Verification

```sh
npm test
```

Tests cover demo routes, fixture shapes, ticket details, privacy styling, and blocked private paths. Frontend/server JavaScript syntax and desktop/mobile browser layouts were checked. These checks use synthetic data and do not validate live backend integrations.

Brand asset origins are recorded in [ASSETS.txt](ASSETS.txt). Logos and photos retain their respective owners' rights.
