# Website checks

With Node.js 22+, npm and Chromium installed, run from the repository root

```sh
cd tests/site && npm ci --ignore-scripts && npm test
```

Set `CHROME` to the browser executable if it differs from `/usr/bin/chromium`.
The tests serve the working tree through Playwright request interception.
They check external link syntax without contacting external sites.
