// Checks src/x64.h's encoders against the system disassembler: each instruction below is encoded, the bytes are
// disassembled (Intel syntax), and the text must be what's written beside it. Run by build.py test (natively).
//   c++ -std=c++23 -Isrc tools/x64check.cpp -o build/x64check && build/x64check
#include "../src/x64.h"
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <utility>
using namespace x64;

struct Enc : Asm<Enc> {
  std::vector<Word> c;
  std::vector<Word>& code() { return c; }
  void insBegin() {}
};
int main(int argc, char** argv) {  // argv[1]: a directory for its files
  std::string dir = argc > 1 ? argv[1] : "/tmp";
  std::vector<std::pair<std::string, std::function<void(Enc&)>>> cases = {
      {"mov rax, rbx", [](Enc& a) { a.mov(RAX, RBX); }},
      {"mov r13, rdi", [](Enc& a) { a.mov(R13, RDI); }},
      {"mov rdi, r12", [](Enc& a) { a.mov(RDI, R12); }},
      {"mov r11d, r11d", [](Enc& a) { a.mov32(R11, R11); }},
      {"mov rdi, qword ptr [rsp + 0x18]", [](Enc& a) { a.ld(RDI, mem(RSP, 24)); }},
      {"mov r9, qword ptr [r12]", [](Enc& a) { a.ld(R9, mem(R12)); }},
      {"mov rax, qword ptr [r13]", [](Enc& a) { a.ld(RAX, mem(R13)); }},
      {"mov rax, qword ptr [rbp - 0x8]", [](Enc& a) { a.ld(RAX, mem(RBP, -8)); }},
      {"mov rdx, qword ptr [r15 + 0x12345]", [](Enc& a) { a.ld(RDX, mem(R15, 0x12345)); }},
      {"mov qword ptr [rsp + 0x400], r8", [](Enc& a) { a.st(mem(RSP, 0x400), R8); }},
      {"mov qword ptr [r11 + 8*rcx], rdx", [](Enc& a) { a.st(mem(R11, RCX, 3), RDX); }},
      {"mov rdi, qword ptr [r10 + 8*r11]", [](Enc& a) { a.ld(RDI, mem(R10, R11, 3)); }},
      {"mov qword ptr [rax + 8*r12 + 0x10], r13", [](Enc& a) { a.st(mem(RAX, R12, 3, 16), R13); }},
      {"mov r10d, dword ptr [rax + 0x4]", [](Enc& a) { a.ld32(R10, mem(RAX, 4)); }},
      {"mov dword ptr [r15 + 0x200], r11d", [](Enc& a) { a.st32(mem(R15, 0x200), R11); }},
      {"movsxd rax, dword ptr [r11 + 4*rcx]", [](Enc& a) { a.lds32(RAX, mem(R11, RCX, 2)); }},
      {"movzx r10d, byte ptr [rax]", [](Enc& a) { a.ld8(R10, mem(RAX)); }},
      {"movzx r10d, word ptr [rax]", [](Enc& a) { a.ld16(R10, mem(RAX)); }},
      {"movzx eax, byte ptr [r11 + rcx]", [](Enc& a) { a.ld8(RAX, mem(R11, RCX, 0)); }},
      {"mov byte ptr [r11 + rcx], r10b", [](Enc& a) { a.st8(mem(R11, RCX, 0), R10); }},
      {"mov byte ptr [r11 + rcx], al", [](Enc& a) { a.st8(mem(R11, RCX, 0), RAX); }},
      {"mov byte ptr [rax], sil", [](Enc& a) { a.st8(mem(RAX), RSI); }},
      {"lea rdi, [r14 + rax + 0x1]", [](Enc& a) { a.lea(RDI, mem(R14, RAX, 0, 1)); }},
      {"lea r11, [rsp + 0x30]", [](Enc& a) { a.lea(R11, mem(RSP, 48)); }},
      {"lea rax, [r14 + 0x4]", [](Enc& a) { a.lea(RAX, mem(R14, 4)); }},
      {"lea r10, [rip]", [](Enc& a) { a.lea(R10, ripRel()); }},
      {"mov esi, 0x7", [](Enc& a) { a.movi(RSI, 7); }},
      {"mov r9d, 0x7", [](Enc& a) { a.movi(R9, 7); }},
      {"mov rax, -0x2", [](Enc& a) { a.movi(RAX, (uint64_t)-2); }},
      {"movabs r14, 0x7ffc000000000000", [](Enc& a) { a.movi(R14, 0x7ffc000000000000); }},
      {"mov qword ptr [r10], 0x6", [](Enc& a) { a.sti(mem(R10), 6); }},
      {"add rax, 0x1", [](Enc& a) { a.alui(ADD, RAX, 1); }},
      {"sub rsp, 0x1000", [](Enc& a) { a.alui(SUB, RSP, 0x1000); }},
      {"and rax, -0x2", [](Enc& a) { a.alui(AND, RAX, -2); }},
      {"cmp r10d, 0x3fff", [](Enc& a) { a.alui(CMP, R10, 0x3fff, false); }},
      {"cmp dword ptr [r15], 0x0", [](Enc& a) { a.alui(CMP, mem(R15, 0), 0, false); }},
      {"sub qword ptr [r15 + 0x400], 0x1", [](Enc& a) { a.alui(SUB, mem(R15, 0x400), 1); }},
      {"cmp rdi, r14", [](Enc& a) { a.alu(CMP, RDI, R14); }},
      {"sub r10, qword ptr [rax + 0x8]", [](Enc& a) { a.alu(SUB, R10, mem(RAX, 8)); }},
      {"cmp r10d, dword ptr [r15 + 0x1004]", [](Enc& a) { a.alu(CMP, R10, mem(R15, 0x1004), false); }},
      {"or rdi, r14", [](Enc& a) { a.alu(OR, RDI, R14); }},
      {"xor edx, edx", [](Enc& a) { a.alu(XOR, RDX, RDX, false); }},
      {"cmp rsp, qword ptr [r15 + 0x8]", [](Enc& a) { a.alu(CMP, RSP, mem(R15, 8)); }},
      {"test rax, r14", [](Enc& a) { a.test(RAX, R14); }},
      {"shr rax, 0x32", [](Enc& a) { a.shift(SHR, RAX, 50); }},
      {"shl r10, 0x10", [](Enc& a) { a.shift(SHL, R10, 16); }},
      {"shl r11, cl", [](Enc& a) { a.shiftCl(SHL, R11); }},
      {"sar rax, cl", [](Enc& a) { a.shiftCl(SAR, RAX); }},
      {"not rax", [](Enc& a) { a.notr(RAX); }},
      {"bt r11, 0x20", [](Enc& a) { a.bt(R11, 32); }},
      {"bts rdi, 0x3f", [](Enc& a) { a.bts(RDI, 63); }},
      {"btc rdi, 0x3f", [](Enc& a) { a.btc(RDI, 63); }},
      {"sete al", [](Enc& a) { a.setcc(E, RAX); }},
      {"setnp cl", [](Enc& a) { a.setcc(NP, RCX); }},
      {"and al, cl", [](Enc& a) { a.and8(RAX, RCX); }},
      {"or al, cl", [](Enc& a) { a.or8(RAX, RCX); }},
      {"movzx eax, al", [](Enc& a) { a.movzx8(RAX, RAX); }},
      {"jmp .", [](Enc& a) { a.jmp(); }},
      {"jbe .", [](Enc& a) { a.jcc(BE); }},
      {"call .", [](Enc& a) { a.call(); }},
      {"call rax", [](Enc& a) { a.call(RAX); }},
      {"call qword ptr [r15 + 0x120]", [](Enc& a) { a.call(mem(R15, 0x120)); }},
      {"jmp qword ptr [r10 + 0x8]", [](Enc& a) { a.jmp(mem(R10, 8)); }},
      {"jmp rax", [](Enc& a) { a.jmp(RAX); }},
      {"push r15", [](Enc& a) { a.push(R15); }},
      {"pop rbp", [](Enc& a) { a.pop(RBP); }},
      {"movq xmm0, rdi", [](Enc& a) { a.movq(0, RDI); }},
      {"movq rdi, xmm0", [](Enc& a) { a.movqx(RDI, 0); }},
      {"movq xmm9, r10", [](Enc& a) { a.movq(9, R10); }},
      {"addsd xmm0, xmm1", [](Enc& a) { a.sd(ADDSD, 0, 1); }},
      {"divsd xmm8, xmm15", [](Enc& a) { a.sd(DIVSD, 8, 15); }},
      {"sqrtsd xmm0, xmm0", [](Enc& a) { a.sd(SQRTSD, 0, 0); }},
      {"roundsd xmm2, xmm2, 0x9", [](Enc& a) { a.floorsd(2, 2); }},
      {"roundsd xmm9, xmm12, 0x9", [](Enc& a) { a.floorsd(9, 12); }},
      {"ucomisd xmm1, xmm0", [](Enc& a) { a.ucomisd(1, 0); }},
      {"xorpd xmm3, xmm3", [](Enc& a) { a.xorpd(3, 3); }},
      {"cvtsi2sd xmm3, r10", [](Enc& a) { a.cvtsi2sd(3, R10); }},
      {"cvttsd2si rcx, xmm2", [](Enc& a) { a.cvttsd2si(RCX, 2); }},
      {"cvtss2sd xmm0, xmm0", [](Enc& a) { a.cvtss2sd(0, 0); }},
      {"cvtsd2ss xmm4, xmm4", [](Enc& a) { a.cvtsd2ss(4, 4); }},
      {"mov dword ptr [r15 + 0x4], 0x0", [](Enc& a) { a.sti32(mem(R15, 4), 0); }},
      {"movsd xmm12, qword ptr [rsp + 0x88]", [](Enc& a) { a.movsd(12, mem(RSP, 0x88)); }},
      {"movsd qword ptr [r10 + 0x10], xmm4", [](Enc& a) { a.movsd(mem(R10, 16), 4); }},
      {"movapd xmm9, xmm2", [](Enc& a) { a.movapd(9, 2); }},
      {"vaddpd ymm1, ymm2, ymm3", [](Enc& a) { a.vpd(256, 0x58, 1, 2, 3); }},
      {"vmulpd ymm9, ymm12, ymm15", [](Enc& a) { a.vpd(256, 0x59, 9, 12, 15); }},
      {"vsubpd zmm1, zmm2, zmm3", [](Enc& a) { a.vpd(512, 0x5c, 1, 2, 3); }},
      {"vdivpd zmm17, zmm30, zmm9", [](Enc& a) { a.vpd(512, 0x5e, 17, 30, 9); }},
      {"vaddpd zmm25, zmm8, zmm16", [](Enc& a) { a.vpd(512, 0x58, 25, 8, 16); }},
      {"vsqrtpd ymm4, ymm11", [](Enc& a) { a.vsqrtpd(256, 4, 11); }},
      {"vsqrtpd zmm20, zmm3", [](Enc& a) { a.vsqrtpd(512, 20, 3); }},
      {"vxorpd ymm5, ymm6, ymm14", [](Enc& a) { a.vxorpd(256, 5, 6, 14); }},
      {"vpxorq zmm5, zmm22, zmm14", [](Enc& a) { a.vxorpd(512, 5, 22, 14); }},
      {"vmovupd ymm3, ymmword ptr [r10 + 8*rax]", [](Enc& a) { a.vmovupd(256, 3, mem(R10, RAX, 3)); }},
      {"vmovupd ymmword ptr [rsi + 8*r9], ymm12", [](Enc& a) { a.vmovupd(256, mem(RSI, R9, 3), 12); }},
      {"vmovupd zmm19, zmmword ptr [r11 + 8*rax]", [](Enc& a) { a.vmovupd(512, 19, mem(R11, RAX, 3)); }},
      {"vmovupd zmmword ptr [rdx + 8*r10], zmm31", [](Enc& a) { a.vmovupd(512, mem(RDX, R10, 3), 31); }},
      {"vbroadcastsd ymm7, qword ptr [rsp - 0x10]", [](Enc& a) { a.vbroadcastsd(256, 7, mem(RSP, -16)); }},
      {"vbroadcastsd zmm18, qword ptr [rsp - 0x10]", [](Enc& a) { a.vbroadcastsd(512, 18, mem(RSP, -16)); }},
      {"vcmpltpd ymm3, ymm4, ymm13", [](Enc& a) { a.vcmppd(256, O_LT, 3, 4, 13); }},
      {"vcmpneqpd ymm3, ymm4, ymm5", [](Enc& a) { a.vcmppd(256, O_NE, 3, 4, 5); }},
      {"vcmpgepd ymm9, ymm4, ymm5", [](Enc& a) { a.vcmppd(256, O_GE, 9, 4, 5); }},
      {"vcmpltpd k1, zmm4, zmm21; vpmovm2q zmm18, k1", [](Enc& a) { a.vcmppd(512, O_LT, 18, 4, 21); }},
      {"vcmpeqpd k1, zmm17, zmm5; vpmovm2q zmm3, k1", [](Enc& a) { a.vcmppd(512, O_EQ, 3, 17, 5); }},
      {"vblendvpd ymm3, ymm4, ymm12, ymm9", [](Enc& a) { a.vblend(256, 3, 9, 12, 4); }},
      {"vpmovq2m k1, zmm20; vblendmpd zmm3 {k1}, zmm4, zmm19", [](Enc& a) { a.vblend(512, 3, 20, 19, 4); }},
      {"vandpd ymm1, ymm2, ymm3", [](Enc& a) { a.vlogic(256, 0, 1, 2, 3); }},
      {"vandnpd ymm1, ymm12, ymm3", [](Enc& a) { a.vlogic(256, 1, 1, 12, 3); }},
      {"vorpd ymm11, ymm2, ymm3", [](Enc& a) { a.vlogic(256, 2, 11, 2, 3); }},
      {"vpandq zmm1, zmm2, zmm23", [](Enc& a) { a.vlogic(512, 0, 1, 2, 23); }},
      {"vpandnq zmm17, zmm2, zmm3", [](Enc& a) { a.vlogic(512, 1, 17, 2, 3); }},
      {"vporq zmm1, zmm18, zmm3", [](Enc& a) { a.vlogic(512, 2, 1, 18, 3); }},
      {"vandpd ymm2, ymm5, ymm14; vpcmpeqq ymm2, ymm2, ymm14; vptest ymm2, ymm2", [](Enc& a) { a.vanyboxed(256, 5, 14, 2); }},
      {"vpandq zmm2, zmm21, zmm14; vpcmpeqq k1, zmm2, zmm14; kortestw k1, k1", [](Enc& a) { a.vanyboxed(512, 21, 14, 2); }},
      {"vcvtps2pd ymm3, xmmword ptr [r10 + 4*rax + 0x10]", [](Enc& a) { a.vcvtps2pd(256, 3, mem(R10, RAX, 2, 16)); }},
      {"vcvtps2pd zmm19, ymmword ptr [r10 + 4*rax + 0x20]", [](Enc& a) { a.vcvtps2pd(512, 19, mem(R10, RAX, 2, 32)); }},
      {"vcvtdq2pd ymm3, xmmword ptr [rdx + 4*rax]", [](Enc& a) { a.vcvtdq2pd(256, 3, mem(RDX, RAX, 2)); }},
      {"vcvtdq2pd zmm20, ymmword ptr [rsi + 4*rax + 0x40]", [](Enc& a) { a.vcvtdq2pd(512, 20, mem(RSI, RAX, 2, 64)); }},
      {"vcvtdq2pd ymm3, xmm3", [](Enc& a) { a.vcvtdq2pd(256, 3, 3); }},
      {"vcvtdq2pd zmm17, ymm17", [](Enc& a) { a.vcvtdq2pd(512, 17, 17); }},
      {"vcvtudq2pd zmm5, ymmword ptr [r11 + 4*rax + 0x20]", [](Enc& a) { a.vcvtudq2pd(512, 5, mem(R11, RAX, 2, 32)); }},
      {"vpmovzxbd xmm4, dword ptr [r10 + rax + 0x4]", [](Enc& a) { a.vpmovzxbd(128, 4, mem(R10, RAX, 0, 4)); }},
      {"vpmovzxbd ymm22, qword ptr [r10 + rax + 0x8]", [](Enc& a) { a.evex = true, a.vpmovzxbd(256, 22, mem(R10, RAX, 0, 8)); }},
      {"vcvtpd2ps xmm2, ymm9", [](Enc& a) { a.vcvtpd2ps(256, 2, 9); }},
      {"vcvtpd2ps ymm18, zmm9", [](Enc& a) { a.vcvtpd2ps(512, 18, 9); }},
      {"vmovups xmmword ptr [r11 + 4*rax + 0x10], xmm2", [](Enc& a) { a.vmovups(128, mem(R11, RAX, 2, 16), 2); }},
      {"vmovups ymmword ptr [r11 + 4*rax + 0x20], ymm18", [](Enc& a) { a.evex = true, a.vmovups(256, mem(R11, RAX, 2, 32), 18); }},
      {"vcmpunordpd ymm1, ymm5, ymm5; vblendvpd ymm5, ymm5, ymm7, ymm1", [](Enc& a) { a.vcanon(256, 5, 7, 1); }},
      {"vcmpunordpd k1, zmm21, zmm21; vblendmpd zmm21 {k1}, zmm21, zmm7", [](Enc& a) { a.vcanon(512, 21, 7, 1); }},
      {"vcmpunordps ymm1, ymm5, ymm5; vblendvps ymm5, ymm5, ymm7, ymm1", [](Enc& a) { a.vcanonps(256, 5, 7, 1); }},
      {"vcmpunordps k1, zmm21, zmm21; vblendmps zmm21 {k1}, zmm21, zmm7", [](Enc& a) { a.vcanonps(512, 21, 7, 1); }},
      {"vcmpltpd k3, zmm4, zmm21", [](Enc& a) { a.kcmppd(3, O_LT, 4, 21); }},
      {"kandw k1, k2, k3", [](Enc& a) { a.klogic(0, 1, 2, 3); }},
      {"kandnw k4, k5, k6", [](Enc& a) { a.evex = true, a.klogic(1, 4, 5, 6); }},
      {"korw k7, k1, k2", [](Enc& a) { a.klogic(2, 7, 1, 2); }},
      {"knotw k2, k6", [](Enc& a) { a.knot(2, 6); }},
      {"vblendmpd zmm19 {k5}, zmm4, zmm28", [](Enc& a) { a.kblend(19, 5, 28, 4); }},
      {"vmovupd zmmword ptr [r10 + 8*rax + 0x40] {k2}, zmm20", [](Enc& a) { a.vmovupdk(mem(R10, RAX, 3, 64), 20, 2); }},
      {"vzeroupper", [](Enc& a) { a.vzeroupper(); }},
      {"movss xmm0, dword ptr [r11 + 4*rcx]", [](Enc& a) { a.movss(0, mem(R11, RCX, 2)); }},
      {"movss dword ptr [r11 + 4*rcx], xmm4", [](Enc& a) { a.movss(mem(R11, RCX, 2), 4); }},
  };
  std::string s = ".text\n";
  std::vector<size_t> at;
  for (auto& [text, f] : cases) {
    Enc a;
    f(a);
    s += "c" + std::to_string(at.size()) + ":\n";
    for (Word b : a.c) s += "  .byte " + std::to_string(b) + "\n";
    at.push_back(a.c.size());
  }
  std::string base = dir + "/x64check";
  if (FILE* f = fopen((base + ".s").c_str(), "w")) fputs(s.c_str(), f), fclose(f);
#if __APPLE__
  std::string cmd = "clang -c -arch x86_64 " + base + ".s -o " + base + ".o && objdump -d --no-show-raw-insn -M intel " + base + ".o";
#else
  std::string cmd = "clang -c --target=x86_64-linux-gnu " + base + ".s -o " + base + ".o && objdump -d --no-show-raw-insn -M intel " + base + ".o";
#endif
  FILE* p = popen(cmd.c_str(), "r");
  if (!p) return perror("popen"), 1;
  std::vector<std::string> got;  // each case's instruction, after its cN label
  char line[512];
  while (fgets(line, sizeof line, p)) {
    std::string l = line;
    while (!l.empty() && (l.back() == '\n' || l.back() == ' ')) l.pop_back();
    if (l.ends_with(">:")) { got.push_back(""); continue; }  // <cN>:
    size_t tab = l.find('\t');
    if (tab == std::string::npos || got.empty()) continue;
    std::string ins = l.substr(tab + 1);
    for (char& ch : ins) if (ch == '\t') ch = ' ';
    if (size_t c = ins.find(" <"); c != std::string::npos) ins.resize(c);  // a branch's label
    if (size_t c = ins.find(" #"); c != std::string::npos) ins.resize(c);  // (a comment: a rip address, an immediate)
    while (!ins.empty() && ins.back() == ' ') ins.pop_back();
    if (size_t sp = ins.find(' '); (ins[0] == 'j' || ins.starts_with("call ")) && ins.compare(sp + 1, 2, "0x") == 0)
      ins = ins.substr(0, sp) + " .";  // a rel32 branch: its target is where the bytes happen to be
    if (got.back().empty()) got.back() = ins;
    else got.back() += "; " + ins;
  }
  pclose(p);
  int bad = 0;
  for (size_t i = 0; i < cases.size(); i++) {
    std::string g = i < got.size() ? got[i] : "(nothing)";
    if (g != cases[i].first) bad++, printf("x64: wanted %-42s got %s\n", cases[i].first.c_str(), g.c_str());
  }
  printf("x64 encoders: %zu checked, %d wrong\n", cases.size(), bad);
  return bad != 0;
}
