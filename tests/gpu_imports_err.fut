// A gpu fn calls the gpu fns of a file it imports, reads its gpu vars and uses its types; not its plain fns.
import "lib/glow.fut" as glow
type Light = {x: f32}
gpu fn a(x: f32): f32 { return glow.plain(x) }        // error: glow.plain is not a gpu fn: a gpu fn calls only gpu fns, of its file and of files it imports
gpu fn b(l: Light, m: glow.Light): f32 { return l.x }  // error: two files' structs are named Light, and a shader holds one struct of a name: rename one
gpu fn c(x: f32): f32 { var f = glow.plain return x }  // error: glow.plain is not a gpu var
