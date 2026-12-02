'use strict';
// Reproducible, code-drawn assets. Runtime uses PNG for Samsung TV compatibility.
const path = require('node:path');
const {chromium} = require('playwright');
const icons = {
  'apple-source.png': '<svg viewBox="0 0 160 140"><path fill="#80e0b0" d="M83 31c-2-14 8-24 23-25 0 14-9 24-23 25z"/><path fill="#f3f6fa" d="M81 43c-14-10-37-8-45 8-15 26 1 61 15 75 9 10 18 2 29 2 12 0 20 8 29-2 8-9 16-22 20-34-22-9-24-31-5-42-10-15-29-17-43-7z"/></svg>',
  'console-source.png': '<svg viewBox="0 0 180 140"><rect fill="#eb606a" x="22" y="23" width="58" height="100" rx="19"/><rect fill="#6ab7e8" x="100" y="23" width="58" height="100" rx="19"/><circle fill="#202c3b" cx="51" cy="52" r="11"/><path fill="#202c3b" d="M47 78h8v8h8v8h-8v8h-8v-8h-8v-8h8z"/><circle fill="#202c3b" cx="129" cy="92" r="11"/><circle fill="#202c3b" cx="121" cy="49" r="4"/><circle fill="#202c3b" cx="139" cy="49" r="4"/></svg>'
};
(async () => {
  const browser = await chromium.launch({headless: true, channel: 'chromium-headless-shell'});
  try {
    const page = await browser.newPage({viewport: {width: 512, height: 448}, deviceScaleFactor: 1});
    for (const [name, markup] of Object.entries(icons)) {
      await page.setContent('<style>html,body{margin:0;background:transparent}svg{display:block;width:512px;height:448px}</style>' + markup);
      await page.screenshot({path: path.resolve(__dirname, '../app', name), omitBackground: true});
    }
  } finally { await browser.close(); }
})().catch(error => { console.error(error); process.exitCode = 1; });
