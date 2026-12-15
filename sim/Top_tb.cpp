#include "hw/SimHeader.h"
#include "sim_header.h"
#include "sim_header_golden.h"

#include "TopWrapper.hpp"
#include "logic/LogicContext.h"
#include "dyno/FatContext.h"
#include "hw/HWContext.h"
#include "hw/HWPrinter.h"
#include "hw/HWTypeIDs.h"
#include "hw/passes/DumpPass.h"
#include "hw/passes/ParseDyno.h"
#include "meta/MetaContext.h"
#include "models/BranchHistory.hpp"
#include "models/ReturnStack.hpp"
#include "op/OpContext.h"
#include "sc_stub.hpp"
#include "sim_header.h"
#include "support/Debug.h"
#include "support/Ranges.h"
#include <csignal>
#include <memory>
#include <regex>
#include <string_view>
#include <tuple>
/// opt/riscv32-unknown-elf/bin/
#define TOOLCHAIN "riscv32-elf-"

#include <array>
#include <cstdio>
#include <cstring>
#include <getopt.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "Debug.hpp"
#include "Fuzzer.hpp"
#include "Inst.hpp"
#include "Registers.hpp"
#include "Simif.hpp"
#include "slang/slang.hpp"

#define ACCESS_INTERNALS

// #define GET(type, raw) type{sc_bv<type::_size>{(char*)raw}}
#define GET(type, raw)                                                         \
  type {                                                                       \
    sc_bv<type::_size> { (char *)((raw).data().data()) }                       \
  }

uint64_t DEBUG_TIME;

// #define LEN(x) (sizeof((x)) / sizeof((x[0])))
#define C_ARR_LEN(x) (sizeof((x)) / sizeof((x[0])))
#define LEN(x) (x.arrSize())
std::unique_ptr<TopWrapper<ModInst____GTop>> wrap;
std::unique_ptr<TopWrapper<ModInst____Top>> wrap2;
std::vector<uint32_t> pram(1 << 26);

constexpr size_t SqN_Bits = R_UOp::sqN_w;
constexpr size_t SqN_Mask = (1 << SqN_Bits) - 1;
constexpr size_t FetchID_Bits = R_UOp::fetchID_w;
constexpr size_t FetchID_Mask = (1 << FetchID_Bits) - 1;
constexpr size_t Tag_Bits = R_UOp::tagA_w;
constexpr size_t Tag_Mask = (1 << Tag_Bits) - 1;

struct {
  uint32_t lastComSqN;
  uint32_t id = 0;
  uint32_t nextSqN;

  uint64_t committed = 0;

  Inst pd[4];
  Inst de[4];
  Inst insts[1 << SqN_Bits];
  uint32_t phyRF[1 << (Tag_Bits - 1)];
  FetchPacket fetches[1 << FetchID_Bits];
  FetchPacket fetch0;
  FetchPacket fetch1;
  int curCycInstRet = 0;
} state;

double sc_time_stamp() { return wrap ? wrap->main_time : 0; }

std::unique_ptr<Registers> registers;
std::unique_ptr<SpikeSimif> simif;

void WriteRegister(uint32_t rid, uint32_t val) {
#ifdef COSIM
  simif->write_reg(rid, val);
#endif
  registers->WriteRegister(rid, val);
}

static bool kbhit() {
  int buffered;
  ioctl(0, FIONREAD, &buffered);
  if (buffered == 0 && write(fileno(stdin), 0, 0) != 0)
    return 0;
  return buffered != 0;
}

static void HandleInput() {
  // auto emem = wrap->top->top->extMem;
  // if (!emem->inputAvail && kbhit())
  // {
  //     emem->inputAvail = 1;
  //     emem->inputByte = getchar();
  // }
}

void DumpState(FILE *stream, Inst inst) {
  fprintf(stream, "time=%" PRIu64 "\n", wrap->main_time);
  fprintf(stream, "ir=%.8" PRIx64 " ppc=%.8x inst=%.8x sqn=%.2x\n",
          wrap->csr->minstret.u64(), inst.pc, inst.inst, state.lastComSqN);
  for (size_t j = 0; j < 4; j++) {
    for (size_t k = 0; k < 8; k++)
      fprintf(stream, "x%.2zu=%.8x ", j * 8 + k,
              registers->ReadRegister(j * 8 + k));
    fprintf(stream, "\n");
  }
  fprintf(stream, "\n");
}

FILE *konataFile;

void Exit(int code) {
#ifdef KONATA
  fflush(konataFile);
#endif
  wrap->Final();
  fflush(stdout);
  fflush(stderr);
  exit(code);
}

void LogFlush(Inst &inst);

void LogCommit(Inst &inst) {
#ifdef COSIM
  if (simif->doRestore)
    simif->restore_from_top(*wrap, inst);
#endif
  if (inst.interrupt == Inst::IR_SQUASH) {
#ifdef COSIM
    // printf("INTERRUPT %.8x\n", inst.pc);
    simif->take_trap(true, inst.interruptCause, inst.pc,
                     inst.interruptDelegate);
#endif
#ifdef KONATA
    // This is a fake interrupt instruction,
    // show it as flushed in Konata
    LogFlush(inst);
#endif
  } else {
    if (inst.incMinstret)
      state.curCycInstRet++;
    inst.minstret = wrap->csr->minstret.u64() + state.curCycInstRet;

    if (inst.rd != 0 && inst.flags < 6)
      registers->regTagOverride[inst.rd] = inst.tag;

#ifdef COSIM
    uint32_t startPC = simif->get_pc();
    if (int err = simif->cosim_instr(inst)) {
      if (err == 1) {
        fprintf(stdout, "%s test with return code %.8x\n",
                simif->riscvTestReturn == 1 ? "PASSED" : "FAILED",
                simif->riscvTestReturn);
        Exit(simif->riscvTestReturn == 1 ? 0 : 1);
      }

      fprintf(stdout, "ERROR %u (fetchID=%.2x, sqN=%.2x)\n", -err, inst.fetchID,
              inst.sqn);
      DumpState(stdout, inst);

      fprintf(stdout, "\nSHOULD BE\n");
      simif->dump_state(stdout, startPC);
#ifdef KONATA
      fprintf(konataFile, "L\t%u\t%u\t COSIM ERROR \n", inst.id, 0);
      fflush(konataFile);
#endif
      Exit(-1);
    }
#endif

#ifdef KONATA
    fprintf(konataFile, "S\t%u\t0\t%s\n", inst.id, "COM");
    fprintf(konataFile, "R\t%u\t%u\t0\n", inst.id, inst.sqn);
#else
    // DumpState(inst.pc);
#endif
  }
}

static uint64_t hpm4offset = 0;
void LogPredec(Inst &inst) {
#ifdef KONATA
  fprintf(konataFile, "I\t%u\t%u\t%u\n", inst.id, inst.fetchID, 0);
  // For return stack debugging
  /*fprintf(konataFile, "L\t%u\t%u\t (%.5ld) %d %.3x %.3x %.3x %.3x| \n",
     inst.id, 0, main_time, inst.retIdx,
      state.fetches[inst.fetchID].returnAddr[0] * 2 & 0xfff,
      state.fetches[inst.fetchID].returnAddr[1] * 2 & 0xfff,
      state.fetches[inst.fetchID].returnAddr[2] * 2 & 0xfff,
      state.fetches[inst.fetchID].returnAddr[3] * 2 & 0xfff);*/
  if (wrap->main_time > DEBUG_TIME) {
    fprintf(konataFile, "L\t%u\t%u\t[%.5lu]%.8x (%.8x): %s\n", inst.id, 0,
            wrap->main_time, inst.pc, inst.inst,
            simif->disasm(inst.inst).c_str());
    fprintf(konataFile, "S\t%u\t0\t%s\n", inst.id, "DEC");
  }
#endif
}

void LogDecode(Inst &inst) {
#ifdef KONATA
  fprintf(konataFile, "S\t%u\t0\t%s\n", inst.id, "RN");
#endif
}

void LogFlush(Inst &inst) {
#ifdef KONATA
  fprintf(konataFile, "R\t%u\t0\t1\n", inst.id);
#endif
}

void LogRename(Inst &inst) {
#ifdef KONATA
  if (wrap->main_time > DEBUG_TIME) {
    if (inst.fu == 9 || inst.fu == 12)
      fprintf(konataFile, "S\t%u\t0\t%s\n", inst.id, "WFC");
    else
      fprintf(konataFile, "S\t%u\t0\t%s\n", inst.id, "IS");
  }
#endif
}

void LogResult(Inst &inst) {
#ifdef KONATA
  if (wrap->main_time > DEBUG_TIME) {
    fprintf(konataFile, "S\t%u\t0\t%s\n", inst.id, "WFC");
    if (!(inst.tag & (1 << Tag_Bits)))
      fprintf(konataFile, "L\t%u\t%u\tres=%.8x\n", inst.id, 1, inst.result);
  }
#endif
}

void LogExec(Inst &inst) {
#ifdef KONATA
  if (wrap->main_time > DEBUG_TIME) {
    fprintf(konataFile, "S\t%u\t0\t%s\n", inst.id, "EX");
    fprintf(konataFile, "L\t%u\t%u\topA=%.8x \n", inst.id, 1, inst.srcA);
    fprintf(konataFile, "L\t%u\t%u\topB=%.8x \n", inst.id, 1, inst.srcB);
    fprintf(konataFile, "L\t%u\t%u\timm=%.8x \n", inst.id, 1, inst.imm);
  }
#endif
}

void LogIssue(Inst &inst) {
#ifdef KONATA
  fprintf(konataFile, "S\t%u\t0\t%s\n", inst.id, "LD");
#endif
}

void LogCycle() {
  state.curCycInstRet = 0;
  registers->Cycle();
#ifdef KONATA
  fprintf(konataFile, "C\t1\n");
#endif
}

uint32_t mostRecentPC;
void LogInstructions() {
#ifdef COSIM
  // CheckStoreConsistency2();
#endif

  auto core = wrap->top->top->soc->core;

  bool brTaken = core->branch.getBit(0);

#ifdef ACCESS_INTERNALS
  // Issue
  for (size_t i = 0; i < LEN(core->LD_uop); i++) {
    if (!core->stall[i] && core->IS_uop[i].getBit(0)) {
      auto isUOp = GET(IS_UOp, core->IS_uop[i]);
      LogIssue(state.insts[isUOp.sqN]);
    }
  }

  // Execute
  for (size_t i = 0; i < LEN(core->LD_uop); i++) {
    // EX valid
    if ((core->LD_uop[i].getBit(0)) && !core->stall[i]) {
      auto exUOp = GET(EX_UOp, core->LD_uop[i]);

      uint32_t sqn = exUOp.sqN;
      state.insts[sqn].srcA = exUOp.srcA;
      state.insts[sqn].srcB = exUOp.srcB;
      state.insts[sqn].imm = exUOp.imm;
      LogExec(state.insts[sqn]);
    }
  }

  // Flags
  for (size_t i = 0; i < LEN(core->flagUOps); i++) {

    // WB valid
    if ((core->flagUOps[i].getBit(0)) && !(core->flagUOps[i].getBit(1))) {
      auto flagsUOp = GET(FlagsUOp, core->flagUOps[i]);
      uint32_t sqn = flagsUOp.sqN;
      state.insts[sqn].flags = flagsUOp.flags;

      // FP ops use a different flag encoding. These are not traps, so ignore
      // them.
      const auto fp = {FuncUnit::FU_FPU, FuncUnit::FU_FMUL, FuncUnit::FU_FDIV};
      if (std::find(fp.begin(), fp.end(), state.insts[sqn].fu) != fp.end()) {
        if (state.insts[sqn].flags >= Flags::FLAGS_LD_MA &&
            state.insts[sqn].flags < Flags::FLAGS_ST_PF)
          state.insts[sqn].flags = 0;
      }

      LogResult(state.insts[sqn]);
    }
  }

  // Result
  for (size_t i = 0; i < LEN(core->resultUOps); i++) {
    // WB valid
    if ((core->resultUOps[i].getBit(0))) {
      auto resultUOp = GET(ResultUOp, core->resultUOps[i]);

      uint32_t tag = resultUOp.tagDst;
      uint32_t result = resultUOp.result;
      if (tag < C_ARR_LEN(state.phyRF))
        state.phyRF[tag] = result;
    }
  }

  // Commit
  {
    uint32_t curComSqN = core->ROB_curSqN;
    for (size_t i = 0; i < LEN(core->comUOps); i++) {
      if ((core->comUOps[i].getBit(0)) && !core->mispredFlush) {
        auto comuOp = GET(CommitUOp, core->comUOps[i]);

        int sqn = comuOp.sqN;

        bool isInterrupt = false;
        bool isXRETinterrupt = false;
        if (core->ROB_trapUOp.getBit(0)) {
          auto trapUOp = GET(Trap_UOp, core->ROB_trapUOp);
          int trapSQN = trapUOp.sqN;
          int flags = trapUOp.flags;
          int rd = trapUOp.rd;
          isInterrupt = (trapSQN == sqn) && flags == 7 && rd == 16;
          isXRETinterrupt =
              (trapSQN == sqn) && ((flags == 5 || flags == 14) &&
                                   core->ifetch->IN_interruptPending);
        }
        state.insts[sqn].interrupt =
            isInterrupt ? Inst::IR_SQUASH : Inst::IR_NONE;
        if (isXRETinterrupt)
          state.insts[sqn].interrupt = Inst::IR_KEEP;
        state.insts[sqn].interruptCause =
            (core->CSR_trapControl[0].getRange(1, 4)).getExactValS();
        state.insts[sqn].interruptDelegate = core->CSR_trapControl.getBit(0);
        state.insts[sqn].incMinstret = (core->ROB_perfcInfo.getBit(i));

        state.lastComSqN = curComSqN;
        if (state.insts[sqn].tag < C_ARR_LEN(state.phyRF))
          state.insts[sqn].result = state.phyRF[state.insts[sqn].tag];
        LogCommit(state.insts[sqn]);
        mostRecentPC = state.insts[sqn].pc;
        state.insts[sqn].valid = false;
      }
    }
  }

  // Branch Taken
  if (brTaken) {
    auto branch = GET(BranchProv, core->branch);

    uint32_t i = (branch.sqN + 1) & SqN_Mask;
    while (i != state.nextSqN) {
      if (state.insts[i].valid)
        LogFlush(state.insts[i]);
      i = (i + 1) & SqN_Mask;
    }

    for (size_t i = 0; i < C_ARR_LEN(state.de); i++) {
      if (state.de[i].valid)
        LogFlush(state.de[i]);
      if (state.pd[i].valid)
        LogFlush(state.pd[i]);
    }
  } else {
    // Rename
    for (size_t i = 0; i < LEN(core->RN_uop); i++)
      if (core->RN_uop[i].getBit(0)) {
        auto rnUOp = GET(R_UOp, core->RN_uop[i]);
        int sqn = rnUOp.sqN;
        int fu = rnUOp.fu;
        auto tagDst = rnUOp.tagDst;

        state.insts[sqn].valid = 1;
        state.insts[sqn] = state.de[i];
        state.insts[sqn].sqn = sqn;
        state.insts[sqn].fu = fu;
        state.insts[sqn].tag = tagDst;
        state.nextSqN = (sqn + 1) & SqN_Mask;

        LogRename(state.insts[sqn]);
      }

    // Decode
    if (core->frontendEn && !core->RN_stall) {
      for (size_t i = 0; i < LEN(core->DE_uop); i++)
        if (core->DE_uop[i].getBit(0)) {
          auto deUOp = GET(D_UOp, core->DE_uop[i]);
          state.de[i] = state.pd[i];
          state.de[i].rd = deUOp.rd;
          LogDecode(state.de[i]);
        } else {
          if (state.pd[i].valid)
            LogFlush(state.pd[i]);
          state.de[i].valid = false;
        }
    }
    // Predec
    if (!core->RN_stall && core->frontendEn) {
      for (size_t i = 0; i < LEN(core->PD_instrs); i++)
        if ((core->PD_instrs[i].getBit(0))) {
          auto pdInstr = GET(PD_Instr, core->PD_instrs[i]);
          state.pd[i].valid = true;
          state.pd[i].flags = 0;
          state.pd[i].id = state.id++;
          state.pd[i].pc = pdInstr.pc << 1;
          state.pd[i].inst = pdInstr.instr;
          state.pd[i].fetchID = pdInstr.fetchID;
          state.pd[i].predTarget = pdInstr.predTarget << 1;
          if ((state.pd[i].inst & 3) != 3)
            state.pd[i].inst &= 0xffff;

          LogPredec(state.pd[i]);
        } else
          state.pd[i].valid = false;
    }
  }
  LogCycle();
#endif
}

struct Args {
  std::string progFile;
  std::string deviceTreeFile;
  std::string backupFile;
  std::string memDumpFile;
  std::string dynoFile;
  std::string modelDynoFile = "design2.dyno";
  bool restoreSave = 0;
  uint32_t deviceTreeAddr = 0;
  bool logPerformance = 0;
  size_t programBytes;
  bool fuzz = 0;
  bool testMode = 0;
  uint64_t debugTime = -1;
  uint64_t maxCycles = 0;
  bool verbose = true;
};

static void ParseArgs(int argc, char **argv, Args &args) {
  static struct option long_options[] = {
      {"device-tree", required_argument, 0, 'd'},
      {"backup-file", required_argument, 0, 'b'},
      {"dump-mem", required_argument, 0, 'o'},
      {"perfc", no_argument, 0, 'p'},
      {"test-mode", no_argument, 0, 't'},
      {"fuzz", no_argument, 0, 'f'},
      {"debug-time", required_argument, 0, 'x'},
      {"dyno-file", required_argument, 0, 'i'},
      {"model-dyno", required_argument, 0, 'm'},
      {"max-cycles", required_argument, 0, 'c'},
      {"quiet", no_argument, 0, 'q'},
  };
  int idx;
  int c;
  while ((c = getopt_long(argc, argv, "d:b:o:pftx:i:m:c:q", long_options, &idx)) !=
         -1) {
    switch (c) {
    case 'd':
      args.deviceTreeFile = std::string(optarg);
      break;
    case 'b':
      args.backupFile = std::string(optarg);
      break;
    case 'o':
      args.memDumpFile = std::string(optarg);
      break;
    case 'p':
      args.logPerformance = 1;
      break;
    case 'f':
      args.fuzz = 1;
      break;
    case 't':
      args.testMode = 1;
      break;
    case 'x':
      args.debugTime = std::stoull(optarg);
      break;
    case 'i':
      args.dynoFile = std::string(optarg);
      break;
    case 'm':
      args.modelDynoFile = std::string(optarg);
      break;
    case 'c':
      args.maxCycles = std::stoull(optarg);
      break;
    case 'q':
      args.verbose = false;
      break;
    default:
      break;
    }
  }

  if (optind < argc && argv[optind][0] != '+')
    args.progFile = std::string(argv[optind]);

  if (args.progFile.empty()) {
    fprintf(stderr,
            "usage: %s [options] <ELF BINARY>.elf|<BACKUP "
            "FILE>.backup|<ASSEMBLY FILE>\n"
            "Options:\n"
            "\t"
            "--device-tree, -d: Load device tree binary, store address in a1 "
            "at boot.\n"
            "\t"
            "--backup-file, -b: Periodically save state in specified file. "
            "Reload by specifying backup file as "
            "program.\n"
            "\t"
            "--dump-mem, -o:    Dump memory into output file after loading "
            "binary.\n"
            "\t"
            "--perfc, -p:       Periodically dump performance counter stats.\n"
            "\t"
            "--test-mode, -t:   Enable RISC-V test mode.\n"
            "\t"
            "--fuzz, -f:        Enable fuzzing mode.\n",
            argv[0]);
    // clang-format on
    exit(-1);
  }
}

void Initialize(int argc, char **argv, Args &args) {
  ParseArgs(argc, argv, args);

  if (args.progFile.find(".backup", args.progFile.size() - 7) !=
      std::string::npos)
    args.restoreSave = true;
  else if (args.progFile.find(".s", args.progFile.size() - 2) !=
               std::string::npos ||
           args.progFile.find(".S", args.progFile.size() - 2) !=
               std::string::npos) {
    if (system((std::string(TOOLCHAIN "as -mabi=ilp32 "
                                      "-march=rv32imac_zicsr_zfinx_zba_zbb_zbs_"
                                      "zicbom_zifencei -o temp.o ") +
                args.progFile)
                   .c_str()) != 0)
      abort();
    if (system(TOOLCHAIN "ld --no-warn-rwx-segments -Tlinker.ld "
                         "test_programs/entry.o temp.o") != 0)
      abort();
    args.progFile = "a.out";
  }

  if (!args.restoreSave) {
    struct ELFSection {
      std::string name;
      size_t addr;
      size_t size;
    };
    std::vector<ELFSection> sections;
    {
      std::string cmd = std::string("readelf -S ") + args.progFile;
      auto readelf = popen(cmd.c_str(), "r");
      char *line = nullptr;
      size_t line_size = 0;
      while (getline(&line, &line_size, readelf) != -1) {
        auto regex = std::regex("\\s*\\[\\s*[0-9]+\\]\\s+([a-zA-Z\\.]+)\\s+([a-"
                                "zA-Z]+)\\s+([0-9a-fA-F]+)\\s+([0-9a-"
                                "fA-F]+)\\s+([0-9a-fA-F]+)");
        std::string line_str(line);
        free(line);
        line = nullptr;

        std::smatch smatch;
        auto begin =
            std::sregex_iterator(line_str.begin(), line_str.end(), regex);
        auto end = std::sregex_iterator();

        if (begin != end) {
          std::smatch match = *begin;
          if (match[2] == "PROGBITS")
            sections.push_back(ELFSection{match[1],
                                          std::stoul(match[3], nullptr, 16),
                                          std::stoul(match[5], nullptr, 16)});
        }
      }
    }

    size_t numProgBytes = 0;

    for (auto &section : sections) {
      uint8_t *dstBytes = (uint8_t *)pram.data() + (section.addr & ~0x80000000);
      size_t maxSize =
          pram.size() * sizeof(uint32_t) - (dstBytes - (uint8_t *)pram.data());

      auto filename = section.name + ".bin";
      auto cmd = ("objcopy -I elf32-little -j ") + section.name +
                 (" -O binary " + args.progFile + " " + filename);
      if (system(cmd.c_str()) == -1)
        abort();

      FILE *f = fopen(filename.c_str(), "rb");
      if (!f)
        abort();
      numProgBytes += fread(dstBytes, sizeof(uint8_t), maxSize, f);
      fclose(f);
    }
    args.programBytes = numProgBytes;

    if (!args.memDumpFile.empty()) {
      FILE *f = fopen(args.memDumpFile.c_str(), "w");
      fwrite(&pram[0], sizeof(uint32_t), numProgBytes, f);
      fclose(f);
    }

    // Device Tree
    args.deviceTreeAddr = 0;
    if (!args.deviceTreeFile.empty()) {
      args.deviceTreeAddr = 0x80000000 + 0x4000000 - 1024 * 1024;
      FILE *dtbFile = fopen(args.deviceTreeFile.c_str(), "rb");
      if (!dtbFile)
        abort();
      fread((char *)pram.data() + args.deviceTreeAddr - 0x80000000,
            sizeof(uint8_t),
            (pram.size() * sizeof(uint32_t)) -
                (args.deviceTreeAddr - 0x80000000),
            dtbFile);
      fclose(dtbFile);
    }
  }
}

void LogPerf() {
  std::array<uint64_t, 16> counters = {
      wrap->csr->mcycle,          wrap->csr->minstret,
      wrap->csr->mhpmcounter[3],  wrap->csr->mhpmcounter[4],
      wrap->csr->mhpmcounter[5],

      wrap->csr->mhpmcounter[6],  wrap->csr->mhpmcounter[7],
      wrap->csr->mhpmcounter[8],  wrap->csr->mhpmcounter[9],
      wrap->csr->mhpmcounter[10], wrap->csr->mhpmcounter[11],

      wrap->csr->mhpmcounter[12], wrap->csr->mhpmcounter[13],
      wrap->csr->mhpmcounter[14], wrap->csr->mhpmcounter[15],
      wrap->csr->mhpmcounter[16],

  };
  static std::array<uint64_t, 16> lastCounters;

  std::array<uint64_t, 16> current;
  for (size_t i = 0; i < counters.size(); i++)
    current[i] = counters[i] - lastCounters[i];

  double ipc = (double)current[1] / current[0];
  double mpki = (double)current[4] / (current[1] / 1000.0);
  double bmrate = ((double)current[3] / current[2]) * 100.0;

  fprintf(stderr, "cycles:             %" PRIu64 "\n", current[0]);
  fprintf(stderr, "instret:            %" PRIu64 " # %f IPC \n", current[1],
          ipc);
  fprintf(stderr, "mispredicts:        %" PRIu64 " # %f MPKI \n", current[4],
          mpki);
  fprintf(stderr, "branch mispredicts: %" PRIu64 " # %f%%\n", current[3],
          bmrate);
  fprintf(stderr, "branches:           %" PRIu64 "\n", current[2]);
  fprintf(stderr, "frontend stalled:   %" PRIu64 " # %f%%\n", current[12 - 1],
          100. * current[12 - 1] / (4 * current[0]));
  fprintf(stderr, "backend stalled:    %" PRIu64 " # %f%%\n", current[13 - 1],
          100. * current[13 - 1] / (4 * current[0]));
  fprintf(stderr, "store stalled:      %" PRIu64 " # %f%%\n", current[14 - 1],
          100. * current[14 - 1] / (4 * current[0]));
  fprintf(stderr, "load stalled:       %" PRIu64 " # %f%%\n", current[15 - 1],
          100. * current[15 - 1] / (4 * current[0]));
  fprintf(stderr, "ROB stalled:        %" PRIu64 " # %f%%\n", current[16 - 1],
          100. * current[16 - 1] / (4 * current[0]));

  fprintf(stderr,
          "%7" PRIu64 " # %2.0f ORD | %7" PRIu64 " # %2.0f BTK | %7" PRIu64
          " # %2.0f BNT\n"
          "%7" PRIu64 " # %2.0f RET | %7" PRIu64 " # %2.0f IBR | %7" PRIu64
          " # %2.0f MEM\n",
          current[5], 100. * current[5] / current[4], current[6],
          100. * current[6] / current[4], current[7],
          100. * current[7] / current[4], current[8],
          100. * current[8] / current[4], current[9],
          100. * current[9] / current[4], current[10],
          100. * current[10] / current[4]);

  lastCounters = counters;
}

void Save(std::string fileName) {
  wrap->save_model(fileName);
#if defined(COSIM) | defined(KONATA)
  FILE *f = fopen((fileName + "_cosim").c_str(), "wb");
  if (fwrite(pram.data(), sizeof(uint32_t), pram.size(), f) != pram.size())
    abort();
  if (fwrite(&state, sizeof(state), 1, f) != 1)
    abort();

  for (auto *model : simif->models)
    model->Save(f);

  fclose(f);
#endif
}

void Restore(std::string fileName) {
  wrap->restore_model(fileName);
#if defined(COSIM) | defined(KONATA)
  FILE *f = fopen((fileName + "_cosim").c_str(), "rb");
  if (fread(pram.data(), sizeof(uint32_t), pram.size(), f) != pram.size())
    abort();
  if (fread(&state, sizeof(state), 1, f) != 1)
    abort();

  for (auto *model : simif->models)
    model->Restore(f);

  fclose(f);

  long offset = state.insts[state.lastComSqN].id;
  for (size_t i = 0; i < 128; i++)
    state.insts[i].id -= offset;
  for (size_t i = 0; i < 4; i++) {
    state.pd[i].id -= offset;
    state.de[i].id -= offset;
  }
  state.id -= offset;
  state.curCycInstRet = 0;
#endif
}

// template <typename As, typename B> void compareRegsInner(As &as, B &b) {
//   std::apply(
//       [&](auto &&...bsms) {
//         (
//             [&]() {
//               if (std::string_view{as.name} == std::string_view{bsms.name}) {
//                 compareRegs(as, bsms);
//               }
//             }(),
//             ...);
//       },
//       b.getAllSubModules());
// }

// template <typename A, typename B> consteval std::vector<std::pair<
// compareRegValues(A &a, B &b) {

//   a.forAllRegs([&](const char* nameA, SimRegisterHandle &handleA) constexpr {
//     b.forAllRegs([&](const char* nameB, SimRegisterHandle &handleB) constexpr
//     {
//       if (std::string_view{nameA} == std::string_view{nameB}) {
//         if (!handleA.isLinked() || !handleB.isLinked())
//           return;
//         auto aVal = handleA.getFull();
//         auto bVal = handleB.getFull();
//         if (!dyno::BigInt::icmpWildcardEqualOp4S(bVal, aVal)) {
//           auto names = handleA.getCtx()
//                           .getCtx<dyno::HWDialectContext>()
//                           .regNameInfo.getNames(handleA.getRef());
//           dyno::dbgs() << "(" << wrap->main_time << ")" << names << ":
//           mismatch "; dyno::dbgs() << aVal << " != " << bVal << "\n\n";
//         }
//     }
//     });
//   });
// }

// template <typename A, typename B> void compareRegs(A &a, B &b) {
//   std::apply([&](auto &&...asms) { (compareRegsInner(asms, b), ...); },
//              a.getAllSubModules());

// }

template <typename As, typename B> void compareRegsInner(As &as, B &b) {
  std::apply(
      [&](auto &&...bsms) {
        (
            [&]() {
              if constexpr (std::string_view{as.name} ==
                            std::string_view{bsms.name}) {
                compareRegs(as, bsms);
              }
            }(),
            ...);
      },
      b.getAllSubModules());
}

template <typename A, typename B>
std::vector<std::pair<SimRegisterHandle *, SimRegisterHandle *>>
compareRegValues(A &a, B &b) {
  std::vector<std::pair<const char *, SimRegisterHandle *>> aElemnns;
  a.forAllRegs([&](const char *nameA, SimRegisterHandle &handleA) constexpr {
    aElemnns.emplace_back(nameA, &handleA);
  });
  std::vector<std::pair<const char *, SimRegisterHandle *>> bElemnns;
  b.forAllRegs([&](const char *nameB, SimRegisterHandle &handleB) constexpr {
    bElemnns.emplace_back(nameB, &handleB);
  });

  std::vector<std::pair<SimRegisterHandle *, SimRegisterHandle *>> rv;
  for (auto [nameA, handleA] : aElemnns) {
    for (auto [nameB, handleB] : bElemnns) {
      if (std::string_view{nameA} == std::string_view{nameB}) {
        rv.emplace_back(handleA, handleB);
      }
    }
  }

  return rv;
}

template <typename A, typename B> void compareRegs(A &a, B &b) {
  std::apply([&](auto &&...asms) { (compareRegsInner(asms, b), ...); },
             a.getAllSubModules());

  auto vec = compareRegValues(a, b);
  for (auto [handleA, handleB] : vec) {
    if (!handleA->isLinked() || !handleB->isLinked())
      continue;
    auto aVal = handleA->getFull();
    auto bVal = handleB->getFull();
    auto names = handleA->getCtx()
                     .template getCtx<dyno::HWDialectContext>()
                     .regNameInfo.getNames(handleA->getRef());

    if (dyno::BigInt::icmpWildcardEqualOp4S(bVal, aVal) !=
        dyno::FourState::S1) {
      dyno::dbgs() << "(" << wrap->main_time << ")" << names << ": mismatch\n";
      dyno::dbgs() << aVal << " !=\n" << bVal << "\n\n";
    }
  }
}

void run_sim(Args &args, uint64_t timeout = 0) {
  // auto wraps = TopWrappers<TopWrapper<ModInst____GTop>>{wrap.get()};
  auto wraps =
      TopWrappers<TopWrapper<ModInst____GTop>, TopWrapper<ModInst____Top>>{
          wrap.get(), wrap2.get()};
  wraps.with_top([](auto *top) { top->clk = 0; });

  simif->models = {
      new ReturnStack(wrap->top->top.get(), simif->processor.get()),
      new BranchHistory(wrap->top->top.get(), simif->processor.get()),
  };

#ifdef KONATA
  konataFile = fopen("trace_konata.txt", "w");
  fprintf(konataFile, "Kanata	0004\n");
#endif

  auto core = wrap->core;

  simif->riscvTestMode = args.testMode;
  DEBUG_TIME = args.debugTime;

  wraps.with_top([](auto *top) { top->en = 0; });
  wraps.with_top([](auto *top) { top->rst = 1; });

  if (args.restoreSave) {
    Restore(args.progFile);
    simif->doRestore = true;
  } else {
    wraps.with_top([](auto *top) {
      for (size_t i = 0; i < top->extMem->mem.arrSize() * 4; i++)
        top->extMem->mem[i >> 2][i & 3] = 0;
      for (size_t i = 0; i < (1 << 16); i++)
        top->extMem->mem[i >> 2][i & 3] = pram[i];
    });
    // wraps.Reset();
    wraps.with_top([](auto *top) { top->rst = 1; });
    for (size_t j = 0; j < 8; j++) {
      wraps.HalfCycle();
      wraps.with_top([&](auto *top) { top->rst = j < 4; });
      if (wrap->top->top->clk && j >= 4)
        compareRegs(*wrap->top->top, *wrap2->top->top);
    }
  }

  if (args.deviceTreeAddr != 0)
    WriteRegister(11, args.deviceTreeAddr);

  const uint64_t perfInterval = 1024 * 1024 * 8;
  uint64_t lastMInstret = wrap->csr->minstret;
  uint64_t nextMinstretPerf = wrap->csr->minstret + perfInterval;

  // Run
  wraps.with_top([](auto *top) { top->en = 1; });
  while (1) {
    if (wrap->top->top->OUT_halt) {
#ifdef ENABLE_FST
      wrap->top->interp.fstWriter.reset();
#endif
      wraps.with_top([](auto *top) { top->en = 0; });
      break;
    }

    wraps.HalfCycle();

    if (wrap->top->top->clk == 1) {
      LogInstructions();
      if (args.verbose)
        printf("%" PRIu64 " cycles\n", wrap->main_time / 2);
    }
    if (wrap->top->top->clk == 1)
      compareRegs(*wrap->top->top, *wrap2->top->top);

    // Input
    if ((wrap->main_time & 0xff) == 0)
      HandleInput();

    if (wrap->top->top->clk == 1 && args.maxCycles != 0 &&
        wrap->main_time / 2 >= args.maxCycles)
      break;

    // Hang Detection
    if ((wrap->main_time & (0x1ffff)) == 0 && !args.restoreSave &&
        !core->ifetch->waitForInterrupt) {
      uint64_t minstret = wrap->csr->minstret;
      if (minstret == lastMInstret) {
        fprintf(stderr, "ERROR: Hang detected\n");
        fprintf(stderr, "ROB_curSqN=%x\n", core->ROB_curSqN.u32());
        DumpState(stderr, (Inst){});
        Exit(-1);
      }
      lastMInstret = minstret;
    }
    if (wrap->csr->minstret >= nextMinstretPerf) {
      if (args.logPerformance)
        LogPerf();
      nextMinstretPerf = wrap->csr->minstret + perfInterval;
    }
    if ((wrap->main_time & 0xffffff) == 0) {
      if (!args.backupFile.empty())
        Save(args.backupFile);
    }
    args.restoreSave = 0;
  }

  // Run a few more cycles ...
  for (int i = 0; i < 128; i = i + 1) {
    wraps.HalfCycle();
  }

  LogPerf();
  if (args.verbose)
    printf("%" PRIu64 " cycles\n", wrap->main_time / 2);
}

void handleSigterm(int) {
#ifdef ENABLE_FST
  std::cout << "flushing fst...\n";
  wrap->top->interp.fstWriter.reset();
  wrap2->top->interp.fstWriter.reset();
#endif
  exit(0); // Exit the program
}

int main(int argc, char **argv) {
  signal(SIGTERM, handleSigterm);
  dyno::FatContext ctx;
  ctx.add<dyno::CoreDialectContext>();
  ctx.add<dyno::MetaDialectContext>();
  ctx.add<dyno::OpDialectContext>();
  ctx.add<dyno::HWDialectContext>();
  ctx.add<dyno::LogicDialectContext>();
  ctx.add<dyno::TypeDialectContext>();

  ctx.getCtx<dyno::TypeDialectContext>().baseTypeNames.registerDialect(
      dyno::DIALECT_HW, dyno::hw::hwTypeDialectTypeNames);

  auto ctx2 = ctx.create();

  ctx2.getCtx<dyno::TypeDialectContext>().baseTypeNames.registerDialect(
      dyno::DIALECT_HW, dyno::hw::hwTypeDialectTypeNames);

  // Verilated::commandArgs(argc, argv); // Remember args
#ifdef TRACE
  Verilated::traceEverOn(true);
#endif

  dyno::dbg_enable_all();
  dyno::dbg_disable_for_id(129);
  Args args;
  Initialize(argc, argv, args);

  dyno::ParseDynoPass parseDyno{ctx};
  parseDyno.config.path = args.dynoFile;
  parseDyno.run();

  dyno::ParseDynoPass parseDyno2{ctx2};
  parseDyno2.config.path = args.modelDynoFile;
  parseDyno2.run();

  wrap = std::make_unique<TopWrapper<ModInst____GTop>>(ctx, "out_ref.fst");
  wrap2 = std::make_unique<TopWrapper<ModInst____Top>>(ctx2, "out.fst");

  registers = std::make_unique<Registers>(wrap->top->top.get());
  simif = std::make_unique<SpikeSimif>(pram, *registers, wrap->main_time);

  wrap->Initial();
  wrap2->Initial();
  run_sim(args);
  wrap->Final();
  wrap2->Final();
}
