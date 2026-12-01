extern fn strlen(str): long !
extern fn abort()
var n=0
test "slow" { sleep(0.04) n=1 expect n==1 }
test "untouched" { expect n==0 }
test "effect" { exec(["/bin/sh","-c","echo once >> marker"]) print("captured") expect strlen("ab")==2 }
test "crash" { abort() }
test "hang" { while true {} }
test "after" { expect strlen("x")==1 }
test "pending" { expect todoFn() }
