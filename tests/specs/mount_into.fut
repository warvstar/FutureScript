// mount(View, target) shows a view in a part of a page that is someone else's (a selector or a node), with no theme
// of fut's, and a reload (ui.refresh()) shows it there again with the new code: a file of views needs no reload() of
// its own. The page around it is left alone.
import "std/ui"

var page = ui.mount("body", fn() { return [ui.el("p", {id: "theirs"}, "the page's own"), ui.el("div", {id: "card"}, [])] })

state clicks = 0
var words = "hello"

view Card {
  div id: "inner" {
    p id: "says" "{words}"
    button id: "b" "clicked {clicks}" on click { clicks += 1 }
  }
}
mount(Card, "#card")

fn text(id) { return ui.htmlOf(ui.find("#{id}")) }

test "a view mounted into an element stays there across a reload, with its state" {
  ui.trigger(ui.find("#b"), "click", nil)
  ui.trigger(ui.find("#b"), "click", nil)
  expect text("card").has("hello") && text("b").has("clicked 2")
  words = "edited"
  ui.refresh()
  expect text("card").has("edited") && text("b").has("clicked 2")
  expect text("theirs").has("the page's own")
  expect text("card").split("id=\"inner\"").len() == 2   // (once: the old one was taken down)
}
