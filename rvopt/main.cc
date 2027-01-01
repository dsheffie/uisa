#include <boost/program_options.hpp>
#include <iostream>
#include "ir.hh"

int main(int argc, char *argv[]) {
  namespace po = boost::program_options;
  std::string file, out, train, dumpf;
  po::options_description desc("rvopt: a big-endian RV32 ELF (linked with -q) to an optimized uisa program");
  desc.add_options()
    ("help,h", "this text")
    ("file,f", po::value<std::string>(&file), "RV32 ELF")
    ("out,o", po::value<std::string>(&out), "uisa assembly to write")
    ("train,t", po::value<std::string>(&train), "profile on this ELF's data: the same program with another input")
    ("gear,g", po::value<int>(&g_opt.gear)->default_value(3), "highest gear: 0 translate, 1 scalar, 2 loops and scheduling, 3 everything")
    ("off", po::value<std::vector<std::string>>()->multitoken(), "passes to leave out")
    ("select", po::value<std::string>(&g_opt.select), "instruction selection: single or tree")
    ("cones", po::value<std::string>(&g_opt.cones), "write the expressions selected, for sketch.py")
    ("sketch", po::value<std::string>(&g_opt.sketch), "sketch.py's answers")
    ("mispredict", po::value<double>(&g_opt.mispredict), "cycles a mispredict costs")
    ("keep", po::value<int>(&g_opt.keep), "registers functions called through pointers leave alone")
    ("verbose,v", po::bool_switch(&g_opt.verbose), "report each pass")
    ("dump", po::value<std::string>(&dumpf), "write the final IR here");
  po::variables_map vm;
  try {
    po::store(po::parse_command_line(argc, argv, desc), vm);
    po::notify(vm);
  }
  catch(const po::error &e) {
    std::cerr << e.what() << "\n";
    return -1;
  }
  if(vm.count("help") or file.empty()) {
    std::cout << desc << "\n";
    return file.empty() ? -1 : 0;
  }
  if(vm.count("off")) {
    for(const std::string &o : vm["off"].as<std::vector<std::string>>()) {
      g_opt.off.insert(o);
    }
  }
  for(;;) {
    bool failed = false;
    prog_t p;
    load_elf(file.c_str(), p);
    if(not(train.empty())) {
      prog_t q;
      load_elf(train.c_str(), q);
      if(not(std::equal(p.mem.begin() + p.text_lo, p.mem.begin() + p.text_hi, q.mem.begin() + q.text_lo)) or p.text_hi != q.text_hi) {
        std::cerr << "the training program's code differs\n";
        return -1;
      }
      p.train = q.mem;
    }
    lift(p);
    optimize(p);
    if(not(dumpf.empty())) {
      FILE *fp = fopen(dumpf.c_str(), "w");
      for(fn_t *f : p.fns) {
        if(not(f->dead)) {
          dump(f, fp);
        }
      }
      fclose(fp);
    }
    if(not(out.empty())) {
      bool again = false;			/* inlining can leave too many values alive for the frame */
      for(const std::string &f : emit(p, out.c_str())) {
        again |= g_opt.whole.insert(f).second;
        failed = true;
      }
      if(again and g_opt.gear >= 3 and g_opt.on("inline")) {
        fprintf(stderr, "rvopt: again, with nothing inlined into them\n");
        continue;
      }
    }
    return failed ? -1 : 0;
  }
}
