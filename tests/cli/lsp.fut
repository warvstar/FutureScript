// lsp_test.fut's client: fut lsp over stdio, as an editor drives it (Content-Length framed JSON-RPC), and the
// positions and URIs it speaks in (UTF-16 columns, percent-encoded file URIs).
import "cli.fut" as cli

pub class Client {
  var pid
  var buf = ""      // what it has written that isn't a whole message yet
  var log = ""      // its stderr
  var pending = []  // messages read while waiting for another
  var id = 0
  fn init() { self.pid = startProcess({cmd: [futPath(), "lsp"], cwd: cli.ROOT, pipeInput: true}) }

  // its next message (waiting for it); raises if it closes its stdout first
  fn next(): map {
    while true {
      var head = self.buf.find("\r\n\r\n")
      if head >= 0 {
        var line = self.buf.slice(0, head)
        if line.slice(0, 16) != "Content-Length: " { throw "a bad header: {line}" }
        var size = parseNum(line.slice(16, len(line)))
        var end = head + 4 + size
        if len(self.buf) >= end {
          var body = self.buf.slice(head + 4, end)
          self.buf = self.buf.slice(end, len(self.buf))
          return parseJson(body)
        }
      }
      var o = readOutput(self.pid)
      if o == nil { throw "the language server closed its stdout; it said:\n{self.log}" }
      self.buf += o.out
      self.log += o.err
    }
  }

  // the first message, read or pending, that match(m) takes
  fn receive(match: fn): map {
    for i in 0..len(self.pending) {
      var m = self.pending[i]
      if match(m) {
        self.pending = self.pending.slice(0, i) + self.pending.slice(i + 1, len(self.pending))
        return m
      }
    }
    while true {
      var m = self.next()
      if match(m) { return m }
      self.pending.push(m)
    }
  }

  // message as JSON-RPC; fragments: in three writes, the header split (as a slow pipe may deliver it)
  fn send(message: map, fragments?) {
    message.jsonrpc = "2.0"
    var body = json(message)
    var header = "Content-Length: {len(body)}\r\n\r\n"
    if fragments == true {
      writeInput(self.pid, header.slice(0, 4))
      writeInput(self.pid, header.slice(4, len(header)) + body.slice(0, 5))
      writeInput(self.pid, body.slice(5, len(body)))
    } else {
      writeInput(self.pid, header + body)
    }
  }

  // a request's whole response
  fn call(method: str, params?): map {
    self.id += 1
    var rid = "request-{self.id}"
    self.send({id: rid, method: method, params: params ?? {}})
    return self.receive(fn(m) { return m.id == rid })
  }

  // a request's result (raises if it was an error)
  fn ask(method: str, params?): any {
    var r = self.call(method, params)
    if r.error != nil { throw "{method}: {json(r.error)}" }
    return r.result
  }

  // a request's error (raises if it succeeded)
  fn askError(method: str, params?): map {
    var r = self.call(method, params)
    if r.error == nil { throw "{method} succeeded: {json(r.result)}" }
    return r.error
  }

  fn notify(method: str, params?, fragments?) { self.send({method: method, params: params ?? {}}, fragments) }

  fn open(uri: str, text: str, fragments?) {
    self.notify("textDocument/didOpen", {textDocument: {uri: uri, languageId: "fut", version: 1, text: text}}, fragments)
  }

  fn change(uri: str, version: num, text: str) {
    self.notify("textDocument/didChange", {textDocument: {uri: uri, version: version}, contentChanges: [{text: text}]})
  }

  fn save(uri: str) { self.notify("textDocument/didSave", {textDocument: {uri: uri}}) }

  fn close(uri: str) { self.notify("textDocument/didClose", {textDocument: {uri: uri}}) }

  // textDocument/method on uri, at line and character when given, with params beside
  fn doc(method: str, uri: str, line?, character?, params?): any {
    var p = params ?? {}
    p.textDocument = {uri: uri}
    if line != nil { p.position = {line: line, character: character} }
    return self.ask("textDocument/" + method, p)
  }

  fn docError(method: str, uri: str, line: num, character: num, params?): map {
    var p = params ?? {}
    p.textDocument = {uri: uri}
    p.position = {line: line, character: character}
    return self.askError("textDocument/" + method, p)
  }

  // the diagnostics published for uri at version (nil: those without one, as after a close)
  fn diagnostics(uri: str, version?): list {
    var m = self.receive(fn(m) { return m.method == "textDocument/publishDiagnostics" && m.params.uri == uri && m.params.version == version })
    return m.params.diagnostics
  }

  // whether a message read so far but not yet taken publishes uri's diagnostics at version
  fn pendingDiagnostics(uri: str, version: num): bool {
    for m in self.pending {
      if m.method == "textDocument/publishDiagnostics" && m.params.uri == uri && m.params.version == version { return true }
    }
    return false
  }

  // shutdown, exit -> its exit status
  fn stop(): num? {
    var r = self.ask("shutdown")
    if r != nil { throw "shutdown answered {json(r)}" }
    self.notify("exit")
    closeInput(self.pid)
    while readOutput(self.pid) != nil { }
    return waitProcess(self.pid).code
  }

  // (after a failure: it mustn't outlive the test)
  fn kill() {
    killProcess(self.pid, "SIGKILL")
    waitProcess(self.pid)
  }
}

// path as a file URI: its bytes percent-encoded except / and the unreserved ones (as Python's Path.as_uri())
pub fn uri(path: str): str {
  var out = "file://"
  var hex = "0123456789ABCDEF"
  for i in 0..len(path) {
    var b = path.byte(i)
    var plain = (b >= 48 && b <= 57) || (b >= 65 && b <= 90) || (b >= 97 && b <= 122) || b == 45 || b == 46 || b == 95 || b == 126 || b == 47
    out += plain ? char(b) : "%" + hex[int(b / 16)] + hex[b % 16]
  }
  return out
}

// s's length in UTF-16 code units (a 4-byte UTF-8 character is two)
pub fn utf16(s: str): num {
  var n = 0
  for i in 0..len(s) {
    var b = s.byte(i)
    if b < 128 || b >= 192 { n += b >= 240 ? 2 : 1 }
  }
  return n
}

// where s has part at or after from (-1: nowhere)
pub fn findFrom(s: str, part: str, from: num): num {
  var i = s.slice(from, len(s)).find(part)
  return i < 0 ? -1 : from + i
}

// where text's line has word (after the text after, when given), in the protocol's terms: [line, character]
pub fn site(text: str, line: num, word: str, after?): list {
  var row = cli.lines(text)[line]
  var start = 0
  if after != nil && after != "" { start = row.find(after) + len(after) }
  var at = findFrom(row, word, start)
  if at < 0 { throw "no '{word}' on line {line}: {row}" }
  return [line, utf16(row.slice(0, at))]
}

// that word's range
pub fn range(text: str, line: num, word: str, after?): map {
  var s = site(text, line, word, after)
  return {start: {line: line, character: s[1]}, end: {line: line, character: s[1] + utf16(word)}}
}

// that word's location in path
pub fn loc(path: str, text: str, line: num, word: str, after?): map {
  return {uri: uri(path), range: range(text, line, word, after)}
}

// a range on one line
pub fn span(line: num, start: num, end: num): map {
  return {start: {line: line, character: start}, end: {line: line, character: end}}
}
