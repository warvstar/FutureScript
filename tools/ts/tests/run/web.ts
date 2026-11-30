// The web platform pieces std/js has: URL, URLSearchParams, Headers, Response, AbortController, fetch's errors.

const u = new URL("/api/items?id=7&tag=a b#top", "https://Example.COM:443/base/page");
console.log(u.href, u.origin, u.host, u.pathname, u.search, u.hash);
console.log(u.searchParams.get("id"), u.searchParams.get("tag"), u.searchParams.has("nope"), u.searchParams.get("nope") === null);
u.searchParams.append("q", "x&y=z");
u.searchParams.delete("id");
console.log(u.toString(), u.searchParams.size);
console.log(new URL("../up/./here?k", "http://h:8080/a/b/c").href, new URL("//cdn.test/x", "https://a.test/").href);
console.log(String(new URL("mailto:someone@example.com")), URL.canParse("nope"), URL.canParse("/x", "http://a"));
try { new URL("not a url"); } catch (e) { console.log((e as Error).name, (e as Error).message); }

const q = new URLSearchParams({ sessionId: "s 1", name: "a+b", empty: "" });
q.set("name", "c/d");
q.sort();
const pairs: string[] = [];
q.forEach((v, k) => pairs.push(`${k}=${v}`));
console.log(q.toString(), pairs.join(";"), new URLSearchParams("?a=1&a=2&b=%20x+y").getAll("a"), new URLSearchParams("b=%20x+y").get("b"));
console.log(encodeURIComponent("a b/é?&=#"), decodeURIComponent("%E2%9C%93%20ok"), encodeURI("http://x/a b?c=d&e"));

const h = new Headers({ "Content-Type": "application/json", "X-Id": "1" });
h.append("x-id", "2");
h.set("Accept", "*/*");
console.log(h.get("content-type"), h.get("X-ID"), h.has("accept"), h.get("missing") === null);
h.delete("accept");
const hs: string[] = [];
h.forEach((v, k) => hs.push(`${k}: ${v}`));
console.log(hs.join(" | "));

async function bodies() {
  const r = new Response('{"a":[1,2]}', { status: 201, headers: { "x-k": "v" } });
  console.log(r.status, r.ok, r.statusText, r.headers.get("x-k"), r.bodyUsed);
  console.log(JSON.stringify(await r.json()), r.bodyUsed);
  try { await r.text(); } catch (e) { console.log((e as Error).name); }
  const bad = new Response("nope", { status: 404 });
  console.log(bad.ok, bad.statusText, await bad.text());
  try { await new Response("{x").json(); } catch (e) { console.log((e as Error).name); }
  const j = Response.json({ ok: true });
  console.log(j.headers.get("content-type"), await j.text());
}

async function aborts() {
  const ac = new AbortController();
  const seen: string[] = [];
  const onAbort = () => seen.push("listener");
  ac.signal.addEventListener("abort", onAbort, { once: true });
  ac.signal.addEventListener("abort", () => seen.push("second"));
  ac.signal.onabort = () => seen.push("onabort");
  console.log(ac.signal.aborted, ac.signal.reason);
  ac.abort();
  ac.abort();
  const r = ac.signal.reason as DOMException;
  console.log(ac.signal.aborted, r.name, r.message, seen.join(","));
  const custom = new AbortController();
  custom.abort("why");
  console.log(custom.signal.reason);
  try { custom.signal.throwIfAborted(); } catch (e) { console.log("threw", e); }
  const any = AbortSignal.any([new AbortController().signal, AbortSignal.abort("first")]);
  console.log(any.aborted, any.reason);
  const t = AbortSignal.timeout(5);
  const keep = setTimeout(() => {}, 1000);  // a timeout signal's timer alone doesn't keep the program running
  await new Promise<void>((resolve) => t.addEventListener("abort", () => resolve()));
  clearTimeout(keep);
  console.log((t.reason as DOMException).name, (t.reason as DOMException).message);
  const parent = new AbortController();
  const child = AbortSignal.any([parent.signal]);
  child.addEventListener("abort", (e) => console.log("child saw", e.type));
  parent.abort();
  console.log(child.aborted, child.reason === parent.signal.reason);
}

async function fetches() {
  try {
    await fetch("http://127.0.0.1:9/");
  } catch (e) {
    console.log((e as Error).name, (e as Error).message);
  }
  const ac = new AbortController();
  ac.abort();
  try { await fetch("http://127.0.0.1:9/", { signal: ac.signal }); } catch (e) { console.log((e as Error).name); }
}

// callbacks that take fewer arguments than they're given; the comma operator
function each(xs: number[], f: (x: number, i: number) => void) { for (let i = 0; i < xs.length; i++) f(xs[i], i); }
let calls = 0;
each([1, 2, 3], () => calls++);
const bump = (n: number) => (calls += n, calls);
console.log(calls, bump(10));

bodies().then(aborts).then(fetches).then(() => console.log("done"));
