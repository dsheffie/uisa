#include "globals.hh"
namespace globals {
  std::string templatePath;
  basicBlock *cBB = nullptr;
  bool verbose = false;
}
#include "regionCFG.hh"
std::map<uint64_t, basicBlock*> basicBlock::bbMap;
std::map<uint64_t, basicBlock*> basicBlock::insMap;
std::map<uint64_t, std::map<uint64_t,uint64_t>> basicBlock::globalEdges;
uint64_t regionCFG::icnt = 0;
uint64_t regionCFG::iters = 0;
std::set<regionCFG*> regionCFG::regionCFGs;
