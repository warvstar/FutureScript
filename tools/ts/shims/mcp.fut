// @modelcontextprotocol/sdk's server for translated TypeScript (server/mcp.js and server/stdio.js): an MCP server
// over stdio, JSON-RPC one message per line. What a tools-only server needs: initialize, ping, tools/list,
// tools/call (arguments checked against the tool's zod shape), notifications/cancelled (the call's extra.signal
// aborts), progress and other notifications through extra.sendNotification. Written in fut: the protocol's
// behavior, not the SDK's code.

import "std/js"
import "./zod.fut" as zod

var VERSIONS = ["2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"]

fn send(msg: map) { print(js.stringify(msg)) }
// a thrown value as the SDK reports it: an Error's message, else the value as text
fn message(e: any): str { return isa(e, js.Error) ? e.message : typeOf(e) == "map" && e.has("message") ? js.string(e["message"]) : js.string(e) }

pub class StdioServerTransport {
  var onmessage: any = nil
  var onclose: any = nil
  var onerror: any = nil
  var reading: any = nil
  fn start() {
    var me = self
    self.reading = js.backgroundCall(spawn readLine(), fn(line) {
      me.reading = nil
      if line == nil { me.closed() return }
      if line.trim() != "" { me.receive(line) }
      me.start()
    })
  }
  // (a line that isn't JSON goes to onerror, as the SDK's: no answer is sent)
  fn receive(line: str) {
    var msg = nil
    try { msg = parseJson(line) } catch e {
      var f = self.onerror
      if f != nil { f(js.caught(e)) }
      return
    }
    var f = self.onmessage
    if f != nil { f(msg) }
  }
  fn send(msg: map) { send(msg) }
  fn closed() { var f = self.onclose if f != nil { f() } }
  fn close() {
    if self.reading != nil { js.backgroundDrop(self.reading.task) self.reading = nil }
    self.closed()
  }
}

// zod's schema (draft 2020-12) as the SDK asks for it: draft 7, $schema first
fn draft7(s: map): map {
  var r = {"$schema": "http://json-schema.org/draft-07/schema#"}
  for k in s.keys() { if k != "$schema" { r[k] = s[k] } }
  return r
}
// a failed parse's issues as the SDK words them: "message at a.b[0]", one a line
fn issuesText(issues: list): str {
  var lines = []
  for i in issues {
    var p = i["path"] ?? []
    if len(p) == 0 { lines.push(i["message"]) continue }
    var at = js.string(p[0])
    for j in 1..len(p) { at += typeOf(p[j]) == "number" ? "[" + js.string(p[j]) + "]" : "." + js.string(p[j]) }
    lines.push(i["message"] + " at " + at)
  }
  return lines.join("\n")
}

class Tool {
  var name: str = ""
  var config: map = {}
  var handler: any = nil
  var schema: any = nil
  var enabled: bool = true
  fn init(name: str, config: map, handler: any) {
    self.name = name
    self.config = config
    self.handler = handler
    var shape = config["inputSchema"]
    if shape != nil { self.schema = isa(shape, zod.Schema) ? shape : zod.object(shape) }
  }
  fn listing(): map {
    // the SDK's fields, in its order (one left out when it isn't set); JSON Schema draft 7, as it writes them
    var t = {name: self.name}
    if self.config["title"] != nil { t.title = self.config["title"] }
    if self.config["description"] != nil { t.description = self.config["description"] }
    t.inputSchema = self.schema == nil ? {type: "object", properties: {}} : draft7(self.schema.jsonSchema("input"))
    if self.config["annotations"] != nil { t.annotations = self.config["annotations"] }
    t.execution = {taskSupport: "forbidden"}
    if self.config["_meta"] != nil { t._meta = self.config["_meta"] }
    if self.config["outputSchema"] != nil {
      var o = self.config["outputSchema"]
      t.outputSchema = draft7((isa(o, zod.Schema) ? o : zod.object(o)).jsonSchema("output"))
    }
    return t
  }
  // the tool's own: enable(), disable(), remove()
  fn enable() { self.enabled = true }
  fn disable() { self.enabled = false }
}

pub class McpServer {
  var info: map = {}
  var options: map = {}
  var tools: map = {}
  var order: list = []
  var transport: any = nil
  var calls: map = {}   // request id (as text) -> its AbortController
  var server: any = nil
  var deferred: bool = false
  fn init(info: map, options?: any) {
    self.info = info
    self.options = options ?? {}
    self.server = self
  }
  fn registerTool(name: str, config: map, handler: any): Tool {
    if self.tools.has(name) { throw js.Error("Tool " + name + " is already registered") }
    var t = Tool(name, config, handler)
    self.tools[name] = t
    self.order.push(name)
    return t
  }
  // server.tool(name, description?, shape?, handler): the older way
  fn tool(name: str, ...rest): Tool {
    var handler = rest[len(rest) - 1]
    var config = {}
    for x in rest.slice(0, len(rest) - 1) {
      if js.typeof(x) == "string" { config.description = x } else { config.inputSchema = x }
    }
    return self.registerTool(name, config, handler)
  }
  fn connect(transport: any): js.Promise {
    self.transport = transport
    var me = self
    transport.onmessage = fn(msg) { me.handle(msg) }
    transport.start()
    return js.promiseResolve(nil)
  }
  fn close(): js.Promise {
    if self.transport != nil { self.transport.close() }
    return js.promiseResolve(nil)
  }
  fn isConnected(): bool { return self.transport != nil }
  fn sendToolListChanged() { send({jsonrpc: "2.0", method: "notifications/tools/list_changed"}) }
  fn sendLoggingMessage(params: map): js.Promise {
    send({jsonrpc: "2.0", method: "notifications/message", params: params})
    return js.promiseResolve(nil)
  }

  fn reply(id: any, result: map) { send({result: result, jsonrpc: "2.0", id: id}) }  // (the SDK's order)
  fn error(id: any, code: num, message: str) { send({jsonrpc: "2.0", id: id, error: {code: code, message: message}}) }

  fn handle(msg: any) {
    if js.typeof(msg) != "object" || msg == nil { return }
    var method = msg["method"]
    var id = msg["id"]
    var params = msg["params"] ?? {}
    if method == nil { return }  // a response to something we sent: nothing here asks
    if method == "initialize" || method == "ping" || method == "tools/list" || method == "tools/call" {
      if !self.deferred {  // (the SDK answers a request it handles from a promise, one it doesn't at once)
        var me = self
        js.queueMicrotask(fn() { me.deferred = true me.handle(msg) me.deferred = false })
        return
      }
    }
    if method == "initialize" {
      var asked = params["protocolVersion"]
      var r = {protocolVersion: js.includes(VERSIONS, asked) ? asked : VERSIONS[0], capabilities: {tools: {listChanged: true}},
        serverInfo: self.info}
      if self.options["instructions"] != nil { r.instructions = self.options["instructions"] }
      self.reply(id, r)
      return
    }
    if method == "notifications/initialized" { return }
    if method == "ping" { self.reply(id, {}) return }
    if method == "notifications/cancelled" {
      var key = js.string(params["requestId"])
      if self.calls.has(key) { var c = self.calls[key] self.calls.remove(key) c.abort(params["reason"] ?? "cancelled") }
      return
    }
    if method == "tools/list" {
      var list = []
      for n in self.order { if self.tools[n].enabled { list.push(self.tools[n].listing()) } }
      self.reply(id, {tools: list})
      return
    }
    if method == "tools/call" { self.call(id, params) return }
    if id != nil { self.error(id, -32601, "Method not found") }
  }

  fn call(id: any, params: map) {
    var name = params["name"]
    var tool = self.tools.has(name) ? self.tools[name] : nil
    if tool == nil || !tool.enabled {
      self.reply(id, {content: [{type: "text", text: "MCP error -32602: Tool " + js.string(name) + " not found"}], isError: true})
      return
    }
    var args = params["arguments"] ?? {}
    if tool.schema != nil {
      var r = tool.schema.safeParse(args)
      if !r.success {
        var text = "MCP error -32602: Input validation error: Invalid arguments for tool " + name + ": " + issuesText(r.error.issues)
        var me = self
        js.queueMicrotask(fn() { me.reply(id, {content: [{type: "text", text: text}], isError: true}) })  // (the SDK's parse is async)
        return
      }
      args = r.data
    }
    var ctl = js.AbortController()
    var key = js.string(id)
    self.calls[key] = ctl
    var me = self
    var meta = params["_meta"] ?? {}
    var extra = {signal: ctl.signal, requestId: id, _meta: meta,
      sendNotification: fn(n) { send({jsonrpc: "2.0", method: n["method"], params: n["params"]}) return js.promiseResolve(nil) },
      sendRequest: fn(r) { return js.promiseReject(js.Error("sendRequest isn't supported")) }}
    var done = fn(result) {
      if !me.calls.has(key) { return }  // cancelled: no answer, as the protocol asks
      me.calls.remove(key)
      me.reply(id, result)
    }
    var p = nil
    try {
      p = tool.schema != nil ? js.fcall(tool.handler, args, extra) : js.fcall(tool.handler, extra)
    } catch e {
      done({content: [{type: "text", text: message(js.caught(e))}], isError: true})
      return
    }
    js.promiseResolve(p).then(done, fn(e) {
      var err = js.caught(e)
      done({content: [{type: "text", text: message(err)}], isError: true})
    })
  }
}
