// Bundle the Cloudflare exports named in an application's descriptor. All handlers live in its Wika program.
import { copyFileSync, mkdirSync, writeFileSync } from "node:fs";
import { join } from "node:path";

const ident = /^[A-Za-z_$][\w$]*$/;
function identifier(name) {
  if (!ident.test(name) || typeof name !== "string") throw new Error("Invalid Worker export name: " + name);
  return name;
}
const quoted = JSON.stringify;

export function writeWorkerEntry(out, config) {
  for (const file of ["durable-runtime.js", ...(config.live ? ["live-source-worker.mjs", "source-delta.mjs"] : [])]) {
    copyFileSync(new URL(file, import.meta.url), join(out, file));
  }
  // With a live server (config.live.server), the Durable Objects supervise facets of its code and the route runs in it
  const server = !!config.live?.server;
  const lines = [
    'import { openProgram } from "./worker.js";',
    'import { durableClass, liveDurableClass, liveWorkerHandler, workerHandler } from "./durable-runtime.js";',
  ];
  if (config.requestActions) {
    const folder = join(out, "std/cloudflare");
    mkdirSync(folder, { recursive: true });
    copyFileSync(new URL("../std/cloudflare/bindings.js", import.meta.url), join(folder, "bindings.js"));
    lines.push('import * as io from "./std/cloudflare/bindings.js";');
  }
  if (config.live) {
    const { className, ...options } = config.live;
    lines.push('import { liveSourceService } from "./live-source-worker.mjs";',
      `const live = liveSourceService(${quoted(options)});`, `export class ${identifier(className)} extends live.Durable {}`);
  }
  for (const {className, handler, rpc, binding} of config.objects) {
    const base = server
      ? `liveDurableClass(openProgram, ${quoted(handler)}, { live: live.server, binding: ${quoted(binding ?? null)}, className: ${quoted(className)} })`
      : `durableClass(openProgram, ${quoted(handler)})`;
    lines.push(`export class ${identifier(className)} extends ${base} {`);
    // Compatibility with callers already using positional RPCs. New callers use invoke(method, value).
    for (const [method, args] of Object.entries(rpc ?? {})) {
      const keys = Array.isArray(args) ? args.map(identifier) : args == null ? [] : [identifier(args)];
      const arg = Array.isArray(args) ? `{${keys.join(", ")}}` : keys[0] ?? "null";
      lines.push(`  ${identifier(method)}(${keys.join(", ")}) { return this.invoke(${quoted(method)}, ${arg}); }`);
    }
    lines.push("}");
  }
  lines.push(server && config.requestActions
    ? `const handle = liveWorkerHandler(openProgram, ${quoted(config.handler)}, io, live.server);`
    : `const handle = workerHandler(openProgram, ${quoted(config.handler)}${config.requestActions ? ", io" : ""});`,
    "export default { fetch(request, env) {");
  if (config.live) lines.push("  const liveResponse = live.fetch(request, env);", "  if (liveResponse) return liveResponse;");
  if (config.assets) lines.push(
    `  if (!new URL(request.url).pathname.startsWith(${quoted(config.prefix)})) return env[${quoted(config.assets)}].fetch(request);`);
  lines.push("  return handle(request, env);", "} };", "");
  writeFileSync(join(out, "entry.js"), lines.join("\n"));
}

// The live server's entry (program.js), beside a library bundle of the program (web/worker.mjs build): a facet class
// for each Durable Object, and the route's turns (Route), as the deployed Worker's entry (above) names them.
export function writeServerProgram(out, config) {
  copyFileSync(new URL("durable-runtime.js", import.meta.url), join(out, "durable-runtime.js"));
  const lines = [
    'import { openProgram } from "./worker.js";',
    'import { facetClass, routeEntrypoint } from "./durable-runtime.js";',
  ];
  for (const {className, handler} of config.objects) {
    lines.push(`export class ${identifier(className)} extends facetClass(openProgram, ${quoted(handler)}) {}`);
  }
  if (config.requestActions) lines.push(`export class Route extends routeEntrypoint(openProgram, ${quoted(config.handler)}) {}`);
  lines.push("export default { fetch() { return new Response(null, { status: 404 }); } };", "");
  writeFileSync(join(out, "program.js"), lines.join("\n"));
}
