// SEO & GEO static pages for f1champs.cc: /how-it-works/ (+ .md) and /faq/ (+ .md).
// Served by deploy/worker.mjs so crawlers and LLM search bots get verified engineering docs without touching PS3_GAME/.

export const HOW_IT_WORKS_MD = `# How F1 Championship Edition (PS3) Runs in a Browser Without an Emulator

By **Caliko06** — https://github.com/Caliko06

Formula One Championship Edition (Sony PlayStation 3, 2007, Studio Liverpool) runs at https://f1champs.cc/ natively in WebAssembly and WebGL 2. No PS3 emulator (RPCS3), no cloud stream, no plugin.

## Architecture

- **Static PowerPC64 + Cell SPU recompilation:** built on the community static recompilation (\`F1_CE_PS3\`), lifting \`EBOOT.BIN\` and \`ONLINE.BIN\` to C++ and compiling with Emscripten + pthreads into \`f1ce.wasm\` and \`f1ce_online.wasm\` (~5 MB each, Brotli-11).
- **RSX GPU to WebGL 2:** custom browser renderer by Caliko06 translating PS3 RSX command streams to WebGL 2 at 1920x1080 with 4x MSAA.
- **Cell audio to AudioWorklet:** 48 kHz real-time Web Audio pipeline.
- **11 GB Blu-ray streamed on demand:** exact HTTP Range reads (1 MiB blocks) + Brotli grid chunks (\`.brc\`) served from Cloudflare R2 and cached locally in OPFS.
- **Online multiplayer over Cloudflare Durable Objects:** fake LAN / WebSocket lobbies (\`/room\`, \`/rooms\`, \`/practice\`) letting players race worldwide directly from a browser tab.

## Full Writeup & Author

- Source code: https://github.com/Caliko06/f1-championship-edition-browser
- Author: **Caliko06** — https://github.com/Caliko06
`;

export const FAQ_MD = `# F1 Championship Edition in the Browser — FAQ

Built by **Caliko06** — https://github.com/Caliko06

## Is this a PS3 emulator?
No. \`EBOOT.BIN\` and \`ONLINE.BIN\` (Cell PowerPC64 + SPU) were statically recompiled to C++ and compiled to WebAssembly. The PS3's RSX graphics chip is reimplemented in WebGL 2.

## What browser and hardware do I need?
A desktop browser with WebGL 2 and SharedArrayBuffer support (Chrome, Edge, Firefox, or Safari). Phones are not supported yet.

## Does online multiplayer work?
Yes. Grand Prix Online runs through Cloudflare Durable Objects WebSocket lobbies, letting you race other players directly in the browser.

## What circuits and modes are included?
The 2006 Formula One season: 22 cars, 18 circuits (including Monaco, Silverstone, Monza, Suzuka, and Interlagos), Instant Race, Test Drive, Race Weekend, World Championship, Career, and Online.

## Who built f1champs.cc?
**Caliko06**. Portfolio: https://github.com/Caliko06

## Is this affiliated with Formula One Group or Sony?
No. This is an independent technical reverse-engineering and preservation project.
`;

const STYLE = `:root{--bg:#0b0c10;--fg:#f2efe9;--muted:#a8a0b0;--rule:rgba(255,255,255,.12);--accent:#e10600;--mono:ui-monospace,Menlo,monospace}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:400 17px/1.75 system-ui,-apple-system,sans-serif;-webkit-font-smoothing:antialiased}
.wrap{width:min(820px,100% - 32px);margin:0 auto;padding:28px 0 64px}
header{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:12px 20px;padding-bottom:18px;border-bottom:1px solid var(--rule);margin-bottom:36px}
header a{color:var(--fg);text-decoration:none;font-weight:600}header nav{display:flex;flex-wrap:wrap;gap:16px}header nav a{color:var(--muted);font-weight:500;font-size:15px}header nav a:hover,a:hover{color:var(--accent)}
h1{font-size:clamp(30px,4.8vw,44px);line-height:1.12;margin:0 0 12px}h2{font-size:23px;margin:2em 0 .5em;border-top:1px solid var(--rule);padding-top:18px}
p,li{color:#ded9d0}a{color:#ff8a84;text-underline-offset:3px}code{font:500 .88em var(--mono);background:rgba(255,255,255,.08);padding:2px 6px;border-radius:4px;color:#fff}
.meta{color:var(--muted);font-size:15px;margin:0 0 24px}.cta{display:inline-flex;align-items:center;padding:11px 22px;border-radius:999px;background:var(--accent);color:#fff;text-decoration:none;font-weight:600;margin:8px 12px 20px 0}.cta:hover{background:#ff2620;color:#fff}
.cta.ghost{background:transparent;border:1px solid var(--rule);color:var(--fg)}.cta.ghost:hover{border-color:var(--accent);color:var(--accent)}
footer{margin-top:56px;padding-top:20px;border-top:1px solid var(--rule);display:flex;flex-wrap:wrap;gap:16px 22px;font-size:14.5px;color:var(--muted)}`;

function page({ title, description, canonical, mdHref, jsonLd, body }) {
  return `<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>${title}</title>
<meta name="description" content="${description}">
<meta name="author" content="Caliko06">
<meta name="robots" content="index, follow, max-image-preview:large">
<meta name="theme-color" content="#0b0c10">
<link rel="canonical" href="${canonical}">
<link rel="alternate" type="text/markdown" href="${mdHref}">
<link rel="alternate" type="text/plain" href="/llms.txt">
<link rel="icon" href="/favicon.ico" sizes="any">
<meta property="og:type" content="article">
<meta property="og:site_name" content="F1Champs.cc">
<meta property="og:title" content="${title}">
<meta property="og:description" content="${description}">
<meta property="og:url" content="${canonical}">
<meta property="og:image" content="https://f1champs.cc/og.jpg">
<meta property="og:image:type" content="image/jpeg">
<meta name="twitter:card" content="summary_large_image">
<meta name="twitter:creator" content="@Caliko06">
<meta name="twitter:title" content="${title}">
<meta name="twitter:description" content="${description}">
<meta name="twitter:image" content="https://f1champs.cc/og.jpg">
<style>${STYLE}</style>
<script type="application/ld+json">${JSON.stringify(jsonLd)}</script>
</head>
<body>
<div class="wrap">
<header>
  <a href="/">F1Champs.cc</a>
  <nav>
    <a href="/">Play</a>
    <a href="/how-it-works/">How it works</a>
    <a href="/faq/">FAQ</a>
    <a href="https://github.com/Caliko06">Caliko06</a>
  </nav>
</header>
<main>${body}</main>
<footer>
  <a href="/">Play F1</a>
  <a href="https://github.com/Caliko06">Caliko06</a>
  <a href="https://github.com/Caliko06/f1-championship-edition-browser">GitHub</a>
  <a href="/llms.txt">llms.txt</a>
</footer>
</div>
</body>
</html>`;
}

const PERSON = {
  "@type": "Person",
  "@id": "https://github.com/Caliko06#person",
  name: "Caliko06",
  alternateName: ["@Caliko06"],
  url: "https://github.com/Caliko06",
};

export const HOW_IT_WORKS_HTML = page({
  title: "How F1 Championship Edition (PS3) Runs in a Browser · Caliko06",
  description: "PS3 Cell PowerPC64 + SPU statically recompiled to WebAssembly, RSX graphics chip translated to WebGL 2 at 1080p 4x MSAA, 11 GB disc streamed from R2, and Cloudflare Durable Objects multiplayer by Caliko06.",
  canonical: "https://f1champs.cc/how-it-works/",
  mdHref: "/how-it-works.md",
  jsonLd: {
    "@context": "https://schema.org",
    "@graph": [
      {
        "@type": "TechArticle",
        headline: "How F1 Championship Edition (PS3) Runs in a Browser Without an Emulator",
        image: "https://f1champs.cc/og.jpg",
        datePublished: "2026-12-19",
        dateModified: "2026-12-19",
        mainEntityOfPage: "https://f1champs.cc/how-it-works/",
        author: PERSON,
      },
      {
        "@type": "BreadcrumbList",
        itemListElement: [
          { "@type": "ListItem", position: 1, name: "F1Champs.cc", item: "https://f1champs.cc/" },
          { "@type": "ListItem", position: 2, name: "How it works", item: "https://f1champs.cc/how-it-works/" },
        ],
      },
    ],
  },
  body: `<h1>How a PS3 Formula 1 game runs in a browser tab</h1>
<p class="meta">Browser RSX renderer, streaming &amp; multiplayer by <a href="https://github.com/Caliko06">Caliko06</a></p>
<p>Formula One Championship Edition (PlayStation 3, 2007) runs at <a href="/">f1champs.cc</a> natively in WebAssembly and WebGL 2 with no PS3 emulator and no cloud video stream.</p>
<p><a class="cta" href="/">Play F1 now</a></p>
<h2>1. Cell PowerPC64 + SPU to WebAssembly</h2>
<p>Built on top of the community static recompilation (<a href="https://github.com/mauricristiano95-hub/F1_CE_PS3">F1_CE_PS3</a>), the retail disc's <code>EBOOT.BIN</code> and <code>ONLINE.BIN</code> are compiled with Emscripten + pthreads into <code>f1ce.wasm</code> and <code>f1ce_online.wasm</code> (~5 MB each, Brotli-11).</p>
<h2>2. PS3 RSX GPU in WebGL 2 &amp; 48 kHz AudioWorklet</h2>
<p>The custom browser host translates Sony RSX command streams to WebGL 2 at 1920×1080 with 4× MSAA, routes Cell audio to a 48 kHz AudioWorklet, and exposes Gamepad API controls with rumble.</p>
<h2>3. 11 GB Disc Streaming &amp; Online Races</h2>
<p>Circuits stream on demand from Cloudflare R2 using exact 1 MiB HTTP Range reads and pre-compressed Brotli grid chunks (<code>.brc</code>), cached locally in OPFS. Grand Prix Online runs over Cloudflare Durable Objects WebSocket lobbies so players worldwide can race on a virtual LAN.</p>`,
});

export const FAQ_HTML = page({
  title: "F1 Championship Edition Browser FAQ · F1Champs.cc by Caliko06",
  description: "FAQ for playing F1 Championship Edition (PS3, 2007) online in a browser tab at f1champs.cc: static recompilation, browser requirements, online multiplayer, and Caliko06.",
  canonical: "https://f1champs.cc/faq/",
  mdHref: "/faq.md",
  jsonLd: {
    "@context": "https://schema.org",
    "@graph": [
      {
        "@type": "FAQPage",
        mainEntity: [
          {
            "@type": "Question",
            name: "Is f1champs.cc a PS3 emulator?",
            acceptedAnswer: { "@type": "Answer", text: "No. EBOOT.BIN and ONLINE.BIN (PowerPC64 + Cell SPU) were statically recompiled to C++ and compiled to WebAssembly. The RSX graphics chip runs in WebGL 2." },
          },
          {
            "@type": "Question",
            name: "What browser do I need?",
            acceptedAnswer: { "@type": "Answer", text: "A desktop browser with WebGL 2 and SharedArrayBuffer support (Chrome, Edge, Firefox, or Safari). Phones are not supported yet." },
          },
          {
            "@type": "Question",
            name: "Does online multiplayer work?",
            acceptedAnswer: { "@type": "Answer", text: "Yes. Grand Prix Online uses Cloudflare Durable Objects WebSocket lobbies so players can race worldwide from a browser tab." },
          },
          {
            "@type": "Question",
            name: "Who built f1champs.cc?",
            acceptedAnswer: { "@type": "Answer", text: "Caliko06. Portfolio: https://github.com/Caliko06" },
          },
        ],
      },
      {
        "@type": "BreadcrumbList",
        itemListElement: [
          { "@type": "ListItem", position: 1, name: "F1Champs.cc", item: "https://f1champs.cc/" },
          { "@type": "ListItem", position: 2, name: "FAQ", item: "https://f1champs.cc/faq/" },
        ],
      },
    ],
  },
  body: `<h1>F1 Championship Edition in the browser: FAQ</h1>
<p class="meta">Built by <a href="https://github.com/Caliko06">Caliko06</a> · <a href="/how-it-works/">How it works</a></p>
<p><a class="cta" href="/">Play F1</a></p>
<h2>Is this a PS3 emulator?</h2>
<p>No. <code>EBOOT.BIN</code> and <code>ONLINE.BIN</code> (Cell PowerPC64 + SPU) were statically recompiled to C++ and compiled to WebAssembly. The PS3's RSX GPU is translated to WebGL 2.</p>
<h2>What browser and hardware do I need?</h2>
<p>A desktop browser with WebGL 2 and <code>SharedArrayBuffer</code> (Chrome, Edge, Firefox, or Safari). Keyboard and gamepads with rumble work out of the box.</p>
<h2>Does online multiplayer work?</h2>
<p>Yes. Grand Prix Online runs through Cloudflare Durable Objects WebSocket lobbies.</p>
<h2>Who built f1champs.cc?</h2>
<p><a href="https://github.com/Caliko06">Caliko06</a>.</p>`,
});
