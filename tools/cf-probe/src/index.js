// One container per instance type (?instance=standard-2, the default, or standard-4); it starts on the first request
// and stops a minute after the last. GET / returns the probe's report (probe.c).
import { DurableObject } from "cloudflare:workers";

const PORT = 8080;
const TYPES = new Set(["standard-2", "standard-4"]);

export class Probe extends DurableObject {
  async fetch(request) {
    const container = this.ctx.container;
    const instance = new URL(request.url).searchParams.get("instance") || "standard-2";
    if (!container.running) container.start({ image: container.images.base, instance, enableInternet: false });
    await container.setInactivityTimeout(60_000);
    const port = container.getTcpPort(PORT);
    for (let attempt = 0; attempt < 300; attempt++) {
      try {
        const r = await port.fetch("http://container/health", { signal: AbortSignal.timeout(1000) });
        await r.body?.cancel();
        if (r.ok) return port.fetch("http://container/report");
      } catch {}
      await scheduler.wait(200);
    }
    return new Response("the container did not start listening on 8080\n", { status: 504 });
  }
}

export default {
  fetch(request, env) {
    const instance = new URL(request.url).searchParams.get("instance") || "standard-2";
    if (!TYPES.has(instance)) return new Response("instance: standard-2 or standard-4\n", { status: 400 });
    return env.PROBE.getByName(instance).fetch(request);
  },
};
