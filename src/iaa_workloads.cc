#include <qpl/qpl.h>
#include <sched.h>
#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <future>
#include <iostream>
#include <iomanip>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;
constexpr std::uint32_t kLow = 100;
constexpr std::uint32_t kHigh = 199;
// Field column predicates (100M-row virtual table under FIELD_DIR)
constexpr std::uint32_t kVerLo = 2000, kVerHi = 2299;   // create_time version range [2000,2300)
constexpr std::uint32_t kCthiDay = 405;                   // create_time day == 405

enum class Mode {
  Scan,             // qpl_op_scan_range
  ScanEq, ScanNe, ScanLt, ScanLe, ScanGt, ScanGe, ScanNotRange,
  Crc64, Compress, Decompress,
  SplitSW, SplitHW, Fused,
  FVer, FVerF, FCthi, FCthiF,   // field columns: raw scan / fused(decompress+scan)
};

void Check(qpl_status status, std::string_view op) {
  if (status != QPL_STS_OK) {
    throw std::runtime_error(std::string(op) + ": qpl_status=" + std::to_string(status));
  }
}

struct JobDeleter {
  void operator()(qpl_job* job) const {
    qpl_fini_job(job);
    std::free(job);
  }
};
using Job = std::unique_ptr<qpl_job, JobDeleter>;

Job NewJob(qpl_path_t path) {
  std::uint32_t size = 0;
  Check(qpl_get_job_size(path, &size), "qpl_get_job_size");
  auto* p = static_cast<qpl_job*>(std::malloc(size));
  if (!p) throw std::bad_alloc();
  const auto status = qpl_init_job(path, p);
  if (status != QPL_STS_OK) std::free(p);
  Check(status, "qpl_init_job");
  return Job(p);
}

Bytes Compress(const Bytes& raw) {
  z_stream stream{};
  // Restrict match distance to the 4 KiB QPL/IAA history; a 32 KiB stream can return BAD_DIST.
  if (deflateInit2(&stream, 1, Z_DEFLATED, -12, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
    throw std::runtime_error("deflateInit2 failed");
  }
  struct End {
    z_stream* stream;
    ~End() { deflateEnd(stream); }
  } end{&stream};
  Bytes compressed(deflateBound(&stream, raw.size()));
  stream.next_in = const_cast<Bytef*>(raw.data());
  stream.avail_in = raw.size();
  stream.next_out = compressed.data();
  stream.avail_out = compressed.size();
  if (deflate(&stream, Z_FINISH) != Z_STREAM_END) {
    throw std::runtime_error("raw DEFLATE encoding failed");
  }
  compressed.resize(stream.total_out);
  return compressed;
}

struct Block {
  Bytes input;
  Bytes expected;
  std::size_t rows;
  std::uint64_t raw_sum = 0;  // single-pass checksum of the raw column, for inflate-only verification
  mutable std::array<std::uint8_t, 8> crc_prev{};
  mutable bool crc_checked = false;
};

std::vector<Block> MakeBlocks(std::size_t bytes, std::size_t block_bytes, bool compressed, bool clustered) {
  std::mt19937 rng(20261130);
  std::vector<Block> blocks;
  for (std::size_t offset = 0; offset < bytes;) {
    const auto size = std::min(block_bytes, bytes - offset);
    Block block{{}, Bytes((size / 4 + 7) / 8), size / 4};
    Bytes raw(size);
    for (std::size_t i = 0; i < block.rows; ++i) {
      const auto global_row = offset / 4 + i;
      const auto random = rng();
      const auto selector = rng();
      const bool match = clustered ? (global_row / 32) % 100 == 0 : selector % 100 == 0;
      const std::uint32_t value = match ? kLow + random % 100
          : clustered ? 1000 + global_row / 32 % 256 : random >= 1000 ? random : random + 1000;
      for (int b = 0; b < 4; ++b) raw[4 * i + b] = value >> (8 * b);
      if (value >= kLow && value <= kHigh) block.expected[i / 8] |= 1u << (i % 8);
    }
    for (std::uint8_t byte : raw) block.raw_sum += byte;
    if (compressed) {
      block.input = Compress(raw);
    } else {
      block.input = std::move(raw);
    }
    blocks.push_back(std::move(block));
    offset += size;
  }
  return blocks;
}


// Raw DEFLATE inflate (windowBits=-15): QPL/IAA compress emits an unwrapped
// DEFLATE stream, not a zlib-wrapped one.
bool InflateAll(const std::uint8_t* in, std::size_t in_len, std::uint8_t* out, std::size_t cap, std::size_t& written) {
  z_stream stream{};
  if (inflateInit2(&stream, -15) != Z_OK) return false;
  struct End {
    z_stream* s;
    ~End() { inflateEnd(s); }
  } end{&stream};
  stream.next_in = const_cast<Bytef*>(in);
  stream.avail_in = static_cast<uInt>(in_len);
  stream.next_out = out;
  stream.avail_out = static_cast<uInt>(cap);
  const int status = inflate(&stream, Z_FINISH);
  written = static_cast<std::size_t>(stream.total_out);
  return status == Z_STREAM_END;
}

Bytes ReferenceBitmap(const Block& b, Mode mode) {
  Bytes out((b.rows + 7) / 8, 0);
  const auto* v = reinterpret_cast<const std::uint32_t*>(b.input.data());
  for (std::size_t i = 0; i < b.rows; ++i) {
    const auto x = v[i];
    bool m = false;
    switch (mode) {
      case Mode::Scan: m = x >= kLow && x <= kHigh; break;
      case Mode::ScanEq: m = x == kLow; break;
      case Mode::ScanNe: m = x != kLow; break;
      case Mode::ScanLt: m = x < kLow; break;
      case Mode::ScanLe: m = x <= kLow; break;
      case Mode::ScanGt: m = x > kHigh; break;
      case Mode::ScanGe: m = x >= kHigh; break;
      case Mode::ScanNotRange: m = x < kLow || x > kHigh; break;
      default: throw std::invalid_argument("ReferenceBitmap: not a scan-family mode");
    }
    if (m) out[i / 8] |= 1u << (i % 8);
  }
  return out;
}

void DebugDump(const char* tag, const std::vector<std::uint8_t>& v) {
  std::cerr << tag;
  for (std::size_t i = 0; i < v.size() && i < 64; ++i)
    std::cerr << ' ' << std::hex << std::setw(2) << std::setfill('0') << (int)v[i];
  std::cerr << '\n' << std::dec;
}

struct Slot;
void DebugDumpDecoded(const Slot& s);

void SetBuffers(qpl_job& job, const Bytes& input, Bytes& output, std::size_t output_size) {
  job.next_in_ptr = const_cast<std::uint8_t*>(input.data());
  job.available_in = input.size();
  job.next_out_ptr = output.data();
  job.available_out = output_size;
}

struct Slot {
  // inflate is dedicated to the 2-step (split) and inflate-only (decompress) modes.
  // fused performs decompress+scan in one job on `scan`; compress/crc/scan modes need no second job.
  explicit Slot(qpl_path_t path, Mode mode, std::size_t size)
      : scan(NewJob(path)),
        inflate(mode == Mode::Decompress || mode == Mode::SplitSW || mode == Mode::SplitHW
                    ? NewJob(path)
                    : Job{}),
        output((size / 4 + 7) / 8),
        decoded(mode == Mode::Compress ? size * 3 / 2 + 256 : (inflate ? size + 8 : 0)) {}
  Job scan;
  Job inflate;
  Bytes output;
  Bytes decoded;
  const Block* block = nullptr;
  qpl_job* pending = nullptr;

  void CheckInflatedBytes() const {
    std::uint64_t sum = 0;
    const auto n = block->rows * 4;  // trailing padding bytes are not part of the payload
    Bytes reference(n);
    std::size_t written = 0;
    if (!InflateAll(block->input.data(), block->input.size(), reference.data(), reference.size(), written) ||
        written != reference.size() || !std::equal(reference.begin(), reference.end(), decoded.begin()))
      throw std::runtime_error("inflated bytes differ from zlib reference");
    for (std::size_t i = 0; i < n; ++i) sum += decoded[i];
    if (sum != block->raw_sum) {
      if (std::getenv("FBOP_DEBUG")) {
        std::cerr << "DBG decompress sum=" << sum << " raw_sum=" << block->raw_sum << " rows=" << block->rows
                  << " total_out=" << inflate->total_out << '\n';
        DebugDump("DBG in   ", block->input);
        DebugDumpDecoded(*this);
        std::cerr << std::flush;
      }
      throw std::runtime_error("inflated bytes do not match raw checksum");
    }
  }

  qpl_job& PrepareInflate(const Block& b) {
    SetBuffers(*inflate, b.input, decoded, b.rows * 4);
    inflate->op = qpl_op_decompress;
    inflate->flags = QPL_FLAG_FIRST | QPL_FLAG_LAST;
    return *inflate;
  }

  qpl_job& PrepareCrc64(const Block& b) {
    SetBuffers(*scan, b.input, output, 8);
    scan->op = qpl_op_crc64;
    scan->flags = QPL_FLAG_FIRST | QPL_FLAG_LAST;
    scan->crc64_poly = 0xC96C5795D7870F42ULL;  // CRC-64/XZ (reflected ECMA-182)
    scan->crc64 = 0;
    return *scan;
  }

  qpl_job& PrepareCompress(const Block& b) {
    SetBuffers(*scan, b.input, decoded, decoded.size());
    scan->op = qpl_op_compress;
    scan->flags = QPL_FLAG_FIRST | QPL_FLAG_LAST;
    return *scan;
  }

  qpl_job& Prepare(const Block& b, Mode mode) {
    if (mode == Mode::Crc64) return PrepareCrc64(b);
    if (mode == Mode::Compress) return PrepareCompress(b);
    return inflate ? PrepareInflate(b) : PrepareScan(b, mode);
  }

  qpl_job& PrepareScan(const Block& b, Mode mode) {
    auto& job = *scan;
    SetBuffers(job, inflate ? decoded : b.input, output, b.expected.size());
    if (inflate) job.available_in = b.rows * 4;
    std::uint32_t low = kLow, high = kHigh;
    switch (mode) {
      case Mode::SplitHW:
      case Mode::SplitSW:
      case Mode::Fused:
      case Mode::Scan: job.op = qpl_op_scan_range; break;
      case Mode::FVer:
      case Mode::FVerF: job.op = qpl_op_scan_range; low = 2000; high = 2299; break;
      case Mode::FCthi:
      case Mode::FCthiF: job.op = qpl_op_scan_eq; low = high = 405; break;
      case Mode::ScanEq: job.op = qpl_op_scan_eq; low = high = kLow; break;
      case Mode::ScanNe: job.op = qpl_op_scan_ne; low = kLow; break;
      case Mode::ScanLt: job.op = qpl_op_scan_lt; low = high = kLow; break;
      case Mode::ScanLe: job.op = qpl_op_scan_le; low = high = kLow; break;
      case Mode::ScanGt: job.op = qpl_op_scan_gt; low = high = kHigh; break;
      case Mode::ScanGe: job.op = qpl_op_scan_ge; low = high = kHigh; break;
      case Mode::ScanNotRange: job.op = qpl_op_scan_not_range; break;
      default: throw std::invalid_argument("PrepareScan: not a scan-family mode");
    }
    job.flags = QPL_FLAG_OMIT_AGGREGATES | QPL_FLAG_OMIT_CHECKSUMS;
    if (mode == Mode::Fused || mode == Mode::FVerF || mode == Mode::FCthiF)
      job.flags |= QPL_FLAG_DECOMPRESS_ENABLE;
    job.num_input_elements = b.rows;
    job.src1_bit_width = 32;
    job.parser = qpl_p_le_packed_array;
    job.out_bit_width = qpl_ow_nom;
    job.param_low = low;
    job.param_high = high;
    return job;
  }
};

void DebugDumpDecoded(const Slot& s) {
  DebugDump("DBG dec  ", s.decoded);
}

class Worker {
 public:
  Worker(Mode mode, std::size_t depth, std::size_t size, bool software) : mode_(mode), software_(software) {
    slots_.reserve(depth);
    for (std::size_t i = 0; i < depth; ++i) {
      slots_.emplace_back(software || mode_ == Mode::SplitSW ? qpl_path_software : qpl_path_hardware, mode_, size);
    }
  }

  ~Worker() {
    for (auto& slot : slots_) {
      if (!slot.pending || software_) continue;
      const auto status = qpl_wait_job(slot.pending);
      if (status != QPL_STS_OK) std::cerr << "draining qpl_wait_job: " << status << '\n';
    }
  }

  std::uint64_t busy() const { return busy_; }

  void Pass(std::span<const Block> blocks, bool verify) {
    if (mode_ == Mode::SplitSW) {
      auto& slot = slots_.front();
      for (const auto& block : blocks) {
        slot.block = &block;
        Check(qpl_execute_job(&slot.PrepareInflate(block)), "software inflate");
        CheckInflated(slot, verify);
        Check(qpl_execute_job(&slot.PrepareScan(block, mode_)), "software scan");
        CheckResult(slot, verify);
      }
      return;
    }
    std::size_t next = 0;
    std::size_t done = 0;
    while (done != blocks.size()) {
      for (std::size_t i = 0; i < slots_.size() && next < blocks.size(); ++i) {
        auto& slot = slots_[i];
        if (slot.block) continue;
        const auto& block = blocks[next];
        auto& job = slot.Prepare(block, mode_);
        if (!Submit(slot, job)) break;
        slot.block = &block;
        ++next;
      }
      if (pending_.empty()) throw std::runtime_error("IAA queue busy with no local job to retire");
      auto& slot = *pending_.front();
      pending_.pop_front();
      auto* job = slot.pending;
      const auto status = qpl_wait_job(job);
      slot.pending = nullptr;
      Check(status, "qpl_wait_job");
      if (slot.inflate && job == slot.inflate.get()) {
        CheckInflated(slot, verify);
        if (mode_ == Mode::Decompress) {
          slot.block = nullptr;
          ++done;
          continue;
        }
        auto& scan = slot.PrepareScan(*slot.block, mode_);
        if (!Submit(slot, scan)) {
          const auto deadline = Clock::now() + std::chrono::seconds(1);
          do {
            if (Clock::now() >= deadline) throw std::runtime_error("IAA queue stayed busy submitting scan");
            std::this_thread::yield();
          } while (!Submit(slot, scan));
        }
      } else {
        CheckResult(slot, verify);
        slot.block = nullptr;
        ++done;
      }
    }
  }

 private:
  bool Submit(Slot& slot, qpl_job& job) {
    qpl_status status;
    if (software_) {
      status = qpl_execute_job(&job);
      if (status != QPL_STS_OK) {
        throw std::runtime_error(std::string("qpl_execute_job (software): ") + std::to_string(status));
      }
      slot.pending = &job;
      pending_.push_back(&slot);
      return true;
    }
    status = qpl_submit_job(&job);
    if (status == QPL_STS_QUEUES_ARE_BUSY_ERR) {
      ++busy_;
      return false;
    }
    Check(status, "qpl_submit_job");
    slot.pending = &job;
    pending_.push_back(&slot);
    return true;
  }
  static void CheckInflated(const Slot& slot, bool verify) {
    if (slot.inflate->total_out != slot.block->rows * 4) {
      throw std::runtime_error("unexpected inflate output length");
    }
    if (verify) slot.CheckInflatedBytes();
  }

  void CheckResult(Slot& slot, bool verify) {
    const auto& block = *slot.block;
    if (mode_ == Mode::Crc64) {
      // QPL returns the CRC in job->crc64, not through the output buffer.
      const uint64_t value = slot.scan->crc64;
      if (verify) {
        if (!block.crc_checked) {
          std::memcpy(block.crc_prev.data(), &value, 8);
          block.crc_checked = true;
        } else {
          uint64_t previous = 0;
          std::memcpy(&previous, block.crc_prev.data(), 8);
          if (previous != value) throw std::runtime_error("CRC64 differs across passes");
        }
      }
      return;
    }
    if (mode_ == Mode::Compress) {
      const auto out_len = slot.scan->total_out;
      if (out_len == 0) throw std::runtime_error("compress produced no output");
      if (verify) {
        zbuf_.assign(block.rows * 4, 0);
        std::size_t written = 0;
        const bool ok = InflateAll(slot.decoded.data(), out_len, zbuf_.data(), zbuf_.size(), written);
        if (!ok || written != block.rows * 4 ||
            !std::equal(zbuf_.begin(), zbuf_.begin() + written, block.input.begin())) {
          if (std::getenv("FBOP_DEBUG")) {
            std::cerr << "DBG compress out_len=" << out_len << " written=" << written << " ok=" << ok << '\n';
            DebugDump("DBG out  ", slot.decoded);
            DebugDump("DBG raw  ", block.input);
            for (std::size_t i = 0; i < zbuf_.size() && i < 256; ++i) zbuf_[i] &= 0xff;
            DebugDump("DBG unz  ", zbuf_);
            std::cerr << std::flush;
          }
          throw std::runtime_error("compressed stream does not inflate back to the raw block");
        }
      }
      return;
    }
    if (slot.scan->total_out != block.expected.size()) throw std::runtime_error("unexpected bitmap length");
    if (!verify) return;
    if (block.rows % 8) slot.output[block.expected.size() - 1] &= (1u << (block.rows % 8)) - 1;
    {
      // Range-family bitmaps (scan / fused / split-*) can be compared against the stored reference;
      // the comparison-specific ops need a re-derived reference instead.
      Bytes scratch;
      const Bytes* ref = &block.expected;
      if (mode_ != Mode::Scan && mode_ != Mode::Fused && mode_ != Mode::SplitHW &&
          mode_ != Mode::SplitSW && mode_ != Mode::FVer && mode_ != Mode::FVerF &&
          mode_ != Mode::FCthi && mode_ != Mode::FCthiF) {
        scratch = ReferenceBitmap(block, mode_);
        ref = &scratch;
      }
      if (!std::equal(ref->begin(), ref->end(), slot.output.begin())) {
        if (std::getenv("FBOP_DEBUG")) {
          std::cerr << "DBG op=" << (int)mode_ << " total_out=" << slot.scan->total_out << " rows=" << block.rows << "\n";
          DebugDump("DBG out  ", slot.output);
          DebugDump("DBG ref  ", *ref);
          DebugDump("DBG data ", block.input);
          std::cerr << std::flush;
        }
        throw std::runtime_error("bitmap mismatch");
      }
    }
  }
  Mode mode_;
  bool software_ = false;
  std::vector<Slot> slots_;
  std::deque<Slot*> pending_;
  std::vector<std::uint8_t> zbuf_;
  std::uint64_t busy_ = 0;
};

double CpuSeconds() {
  timespec ts{};
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts)) throw std::runtime_error("clock_gettime failed");
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

std::string CpuListJson(const std::vector<int>& cpus) {
  std::string result;
  for (int cpu : cpus) {
    if (!result.empty()) result += ',';
    result += std::to_string(cpu);
  }
  return result;
}

std::size_t Number(std::string_view arg, std::size_t min, std::size_t max) {
  std::size_t end = 0;
  const auto n = std::stoull(std::string(arg), &end);
  if (end != arg.size() || n < min || n > max) throw std::invalid_argument("numeric argument out of range");
  return n;
}

// ---------- Field (100M-row virtual table) workloads ----------
std::uint64_t PopcntBitmap(const Bytes& v) {
  std::uint64_t m = 0;
  for (auto b : v) m += __builtin_popcount(static_cast<std::uint8_t>(b));
  return m;
}

std::vector<std::uint8_t> ReadAllBytes(const std::string& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) throw std::runtime_error("open fail: " + p);
  in.seekg(0, std::ios::end);
  const auto n = static_cast<std::size_t>(in.tellg());
  in.seekg(0);
  std::vector<std::uint8_t> v(n);
  in.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(n));
  if (in.gcount() != static_cast<std::streamsize>(n)) throw std::runtime_error("read fail: " + p);
  return v;
}

bool FieldPred(Mode m, std::uint32_t x) {
  if (m == Mode::FVer || m == Mode::FVerF) return x >= 2000 && x <= 2299;
  if (m == Mode::FCthi || m == Mode::FCthiF) return x == 405;
  return false;
}

struct FieldBuild { std::vector<Block> blocks; std::uint64_t matches = 0; };

// Field block: input = raw column slice (scan op) or the independent DEFLATE
// segment (fused op) whose inflation equals exactly raw[ i*bs .. i*bs + bs ).
FieldBuild MakeFieldBlocks(const std::string& col, const std::string& dir, std::size_t bs,
                           bool fused, Mode m0) {
  const auto raw = ReadAllBytes(dir + "/cols/" + col + ".bin");
  if (raw.empty() || raw.size() % 4 || bs % 4) throw std::invalid_argument("field data and block size must contain whole UInt32 values");
  std::vector<std::uint8_t> comp;
  std::vector<std::uint64_t> idx;
  if (fused) {
    const auto stream = col + "_b" + std::to_string(bs);
    comp = ReadAllBytes(dir + "/ccols/" + stream + ".defl");
    const auto idxb = ReadAllBytes(dir + "/ccols/" + stream + ".defl.idx");
    if (idxb.size() % 8) throw std::runtime_error("invalid field index length");
    idx.resize(idxb.size() / 8);
    std::memcpy(idx.data(), idxb.data(), idxb.size());
  }
  const std::size_t N = (raw.size() + bs - 1) / bs;
  if (fused && idx.size() != N) throw std::runtime_error("invalid field index count");
  FieldBuild out;
  out.blocks.reserve(N);
  for (std::size_t i = 0; i < N; ++i) {
    Block b;
    const auto off = i * bs;
    const auto el = std::min(bs, raw.size() - off);
    const std::size_t nrows = el / 4;
    b.rows = nrows;
    b.expected.assign((nrows + 7) / 8, 0);
    if (fused) {
      const auto c0 = idx[i];
      const auto c1 = (i + 1 < idx.size()) ? idx[i + 1] : comp.size();
      if (c0 >= c1 || c1 > comp.size()) throw std::runtime_error("invalid field compressed offsets");
      b.input.assign(comp.begin() + c0, comp.begin() + c1);
    } else {
      const auto* src = raw.data() + off;
      b.input.assign(src, src + el);
    }
    for (std::size_t k = 0; k < nrows; ++k) {
      const auto p = off + 4 * k;
      const std::uint32_t x = static_cast<std::uint32_t>(raw[p]) |
                              (static_cast<std::uint32_t>(raw[p + 1]) << 8) |
                              (static_cast<std::uint32_t>(raw[p + 2]) << 16) |
                              (static_cast<std::uint32_t>(raw[p + 3]) << 24);
      b.raw_sum += raw[p] + raw[p + 1] + raw[p + 2] + raw[p + 3];
      if (FieldPred(m0, x)) {
        b.expected[k / 8] |= static_cast<std::uint8_t>(1u << (k % 8));
        ++out.matches;
      }
    }
    out.blocks.push_back(std::move(b));
  }
  return out;
}

// ---- field software worker: zlib inflate (fused) + CPU brutescan, per shard ----
#include <zlib.h>
struct FieldSwEngine {
  Mode m;
  z_stream z{}; std::vector<std::uint8_t> dec; std::vector<std::uint8_t> ref;
  bool fused;
  explicit FieldSwEngine(Mode mm, bool ff) : m(mm), fused(ff) {
    if (fused && inflateInit2(&z, -15) != Z_OK) throw std::runtime_error("field inflateInit2 failed");
  }
  ~FieldSwEngine() { if (fused) inflateEnd(&z); }
  void EnsureDec(std::size_t bs) { if (dec.size() < bs) dec.resize(bs); ref.assign((bs / 4 + 7) / 8, 0); }
  void PassShard(std::span<const Block> shard, bool verify) {
    // Software frame works are executed one block at a time (integrate QPL semantics (SW)).
    for (const auto& b : shard) {
      EnsureDec(b.rows * 4);
      std::fill(ref.begin(), ref.end(), 0);
      const std::uint8_t* src = b.input.data();
      if (fused) {
        z.next_in = const_cast<Bytef*>(src); z.avail_in = static_cast<uInt>(b.input.size());
        z.next_out = dec.data(); z.avail_out = static_cast<uInt>(b.rows * 4);
        if (inflate(&z, Z_FINISH) != Z_STREAM_END || z.total_out != b.rows * 4 || z.avail_in != 0)
          throw std::runtime_error("field inflate failed or produced an unexpected length");
        if (inflateReset(&z) != Z_OK) throw std::runtime_error("field inflateReset failed");
      } else {
        src = b.input.data();
      }
      const auto* vals = fused ? dec.data() : src;
      // brutescan
      for (std::size_t k = 0; k < b.rows; ++k) {
        const std::uint32_t x = static_cast<std::uint32_t>(vals[4*k]) |
                                (static_cast<std::uint32_t>(vals[4*k+1]) << 8) |
                                (static_cast<std::uint32_t>(vals[4*k+2]) << 16) |
                                (static_cast<std::uint32_t>(vals[4*k+3]) << 24);
        if (FieldPred(m, x)) ref[k / 8] |= static_cast<std::uint8_t>(1u << (k % 8));
      }
      if (verify) {
        const auto* hw = b.expected.data();
        const std::size_t nb = b.expected.size();
        for (std::size_t i = 0; i < nb; ++i)
          if (hw[i] != ref[i]) throw std::runtime_error("field SW mismatch");
      }
      if (fused && verify) {
        std::uint64_t sum = 0; for (std::size_t i = 0; i < b.rows * 4; ++i) sum += dec[i];
        if (sum != b.raw_sum) throw std::runtime_error("field SW inflate checksum");
      }
    }
  }
};

static inline std::size_t shard_max_len(std::span<const Block> sh) {
  std::size_t m = 0;
  for (const auto& b : sh) m = std::max(m, static_cast<std::size_t>(b.rows) * 4);
  return m ? m : 32;
}

void FieldRun(int argc, char** argv) {
  if (argc != 12)
    throw std::invalid_argument(
        "usage: iaa_workloads field <ver|cthi|cv> <scan|fused> <sw|hw> <dir> "
        "block_bytes(32..64KiB) depth workers warmup_sec measure_sec repeats");
  const std::string colA = argv[2], op = argv[3], pas = argv[4], dir = argv[5];
  const auto block = Number(argv[6], 32, 64 * 1024);
  const auto depth = Number(argv[7], 1, 64);
  const auto threads = Number(argv[8], 1, 16);
  const auto warmup = std::chrono::seconds(Number(argv[9], 0, 60));
  const auto seconds = std::chrono::seconds(Number(argv[10], 1, 600));
  const auto repeats = Number(argv[11], 1, 10);
  const bool fused = op == "fused", soft = pas == "sw";
  if (op != "scan" && op != "fused") throw std::invalid_argument("op must be scan|fused");
  if (pas != "sw" && pas != "hw") throw std::invalid_argument("pass must be sw|hw");
  if (colA != "ver" && colA != "cthi" && colA != "cv") throw std::invalid_argument("col must be ver|cthi|cv");
  if (colA == "cv" && threads < 2) throw std::invalid_argument("cv requires at least 2 workers");

  cpu_set_t allowed;
  if (sched_getaffinity(0, sizeof(allowed), &allowed)) throw std::runtime_error("sched_getaffinity failed");
  std::vector<int> cpus;
  for (int i = 0; i < CPU_SETSIZE; ++i) if (CPU_ISSET(i, &allowed)) cpus.push_back(i);
  if (threads > cpus.size()) throw std::invalid_argument("workers exceed CPUs in affinity mask");

  struct Unit {
    Mode m;
    bool is_sw = false;
    std::unique_ptr<Worker> w;
    std::unique_ptr<FieldSwEngine> sw;
    const std::vector<Block>* blocks = nullptr;
    std::span<const Block> shard;
    std::uint64_t input = 0, logical = 0;
    std::string col;
    std::uint64_t busy() const { return is_sw ? 0 : w->busy(); }
    void Pass(std::span<const Block> sh, bool verify) const {
      if (is_sw) sw->PassShard(sh, verify); else w->Pass(sh, verify);
    }
  };
  std::vector<Unit> units;
  std::vector<std::unique_ptr<std::vector<Block>>> store;  // keeps block buffers alive
  std::uint64_t matches_all = 0;

  auto build = [&](const char* c, int t) {
    const Mode m0 =
        fused ? (c[0] == 'v' ? Mode::FVerF : Mode::FCthiF) : (c[0] == 'v' ? Mode::FVer : Mode::FCthi);
    auto fb = std::make_unique<std::vector<Block>>(MakeFieldBlocks(c, dir, block, fused, m0).blocks);
    const auto tot = fb->size();
    if (static_cast<std::size_t>(t) > tot) throw std::invalid_argument("too few blocks for workers");
    const std::vector<Block>* pb = fb.get();
    store.push_back(std::move(fb));
    for (int i = 0; i < t; ++i) {
      const auto b0 = i * tot / t, b1 = (i + 1) * tot / t;
      Unit u;
      u.m = m0;
      u.is_sw = soft;
      if (soft) {
        u.sw = std::make_unique<FieldSwEngine>(m0, fused);
      } else {
        u.w = std::make_unique<Worker>(m0, depth, block, false);
      }
      u.blocks = pb;
      u.shard = std::span(*pb).subspan(b0, b1 - b0);
      for (const auto& bl : u.shard) {
        u.input += bl.input.size();
        u.logical += bl.rows * 4;
      }
      u.col = c;
      u.Pass(u.shard, true);  // pre-verification pass
      if (soft) u.sw->EnsureDec(shard_max_len(u.shard));
      units.push_back(std::move(u));
    }
    matches_all += PopcntBitmap(
        [&] {
          auto v = Bytes();
          for (const auto& bl : *pb)
            for (auto x : bl.expected) v.push_back(x);
          return v;
        }());
  };
  if (colA == "cv") {
    build("ver", static_cast<int>(threads) / 2);
    build("cthi", static_cast<int>(threads) - static_cast<int>(threads) / 2);
  } else {
    build(colA.c_str(), static_cast<int>(threads));
  }

  auto run_window = [&](std::chrono::seconds duration, std::size_t repeat) {
    std::vector<std::future<std::uint64_t>> results;
    std::uint64_t busy_before = 0;
    for (const auto& u : units) busy_before += u.busy();
    const auto cpu_start = CpuSeconds();
    const auto start = Clock::now();
    const auto until = start + duration;
    for (std::size_t i = 0; i < units.size(); ++i) {
      results.push_back(std::async(std::launch::async, [&, i] {
        cpu_set_t affinity;
        CPU_ZERO(&affinity);
        CPU_SET(cpus[i % cpus.size()], &affinity);
        if (sched_setaffinity(0, sizeof(affinity), &affinity))
          throw std::runtime_error("setting worker CPU failed");
        std::uint64_t passes = 0;
        do {
          units[i].Pass(units[i].shard, false);
          ++passes;
        } while (Clock::now() < until);
        return passes;
      }));
    }
    std::uint64_t input = 0, logical = 0, busy = 0;
    for (std::size_t i = 0; i < units.size(); ++i) {
      const auto passes = results[i].get();
      input += passes * units[i].input;
      logical += passes * units[i].logical;
      busy += units[i].busy();
    }
    const auto wall = std::chrono::duration<double>(Clock::now() - start).count();
    const auto cpu = CpuSeconds() - cpu_start;
    if (repeat) {
      for (auto& u : units) u.Pass(u.shard, true);
      std::cout << "{\"mode\":\"field\",\"col\":\"" << colA << "\",\"op\":\"" << op << "\",\"path\":\"" << pas
                << "\",\"dir\":\"" << dir << "\",\"block_bytes\":" << block
                << ",\"depth\":" << depth << ",\"workers\":" << threads
                << ",\"repeat\":" << repeat << ",\"wall_sec\":" << wall << ",\"cpu_sec\":" << cpu
                << ",\"input_bytes\":" << input << ",\"logical_bytes\":" << logical
                << ",\"input_gbps\":" << input / wall / 1e9 << ",\"logical_gbps\":" << logical / wall / 1e9
                << ",\"cpu_sec_per_tb\":" << cpu * 1e12 / std::max<std::uint64_t>(logical, 1ULL)
                << ",\"compression_ratio\":"
                << static_cast<double>(logical) / static_cast<double>(std::max<std::uint64_t>(input, 1ULL))
                << ",\"matches_per_pass\":" << matches_all
                << ",\"queue_busy\":" << busy - busy_before << ",\"affinity_cpus\":[" << CpuListJson(cpus)
                << "],\"verified\":true}\n" << std::flush;
    }
  };
  if (warmup.count()) run_window(warmup, 0);
  for (std::size_t i = 1; i <= repeats; ++i) run_window(seconds, i);
}


void Run(int argc, char** argv) {
  if (argc != 10) throw std::invalid_argument(
      "usage: iaa_workloads MODE[-sw] random|clustered dataset_mib block_bytes(32..4MiB) depth workers warmup_sec measure_sec repeats\n"
      "  MODE: scan | scan-eq scan-ne scan-lt scan-le scan-gt scan-ge scan-not-range | crc64 | compress | "
      "decompress | split-sw | split-hw | fused\n"
      "  A -sw suffix forces the QPL software (CPU) path for one standalone operation.");
  const std::string_view name = std::string_view(argv[1]), profile = argv[2];
  Mode mode;
  bool soft = false;
  std::string_view base = name;
  if (name == "split-sw") mode = Mode::SplitSW;
  else if (name == "split-hw") mode = Mode::SplitHW;
  else if (name == "fused") mode = Mode::Fused;
  else {
    if (base.size() > 3 && base.substr(base.size() - 3) == "-sw") {
      soft = true;
      base = base.substr(0, base.size() - 3);
    }
    if (base == "scan") mode = Mode::Scan;
    else if (base == "scan-eq") mode = Mode::ScanEq;
    else if (base == "scan-ne") mode = Mode::ScanNe;
    else if (base == "scan-lt") mode = Mode::ScanLt;
    else if (base == "scan-le") mode = Mode::ScanLe;
    else if (base == "scan-gt") mode = Mode::ScanGt;
    else if (base == "scan-ge") mode = Mode::ScanGe;
    else if (base == "scan-not-range") mode = Mode::ScanNotRange;
    else if (base == "crc64") mode = Mode::Crc64;
    else if (base == "compress") mode = Mode::Compress;
    else if (base == "decompress") mode = Mode::Decompress;
    else throw std::invalid_argument("unknown workload mode");
  }
  if (mode == Mode::SplitSW && !soft) soft = true;
  if (profile != "random" && profile != "clustered") throw std::invalid_argument("unknown data profile");
  const auto bytes = Number(argv[3], 1, 8192) * 1024 * 1024;
  const auto block = Number(argv[4], 32, 4 * 1024 * 1024);  // per-operation block size, bytes (min 32)
  if (block % 4) throw std::invalid_argument("block size must be a multiple of 4 bytes");
  const auto depth = Number(argv[5], 1, 64);
  const auto threads = Number(argv[6], 1, 16);
  const auto warmup = std::chrono::seconds(Number(argv[7], 0, 60));
  const auto seconds = std::chrono::seconds(Number(argv[8], 1, 600));
  const auto repeats = Number(argv[9], 1, 10);
  if (mode == Mode::SplitSW && depth != 1) throw std::invalid_argument("split-sw requires depth 1");
  cpu_set_t allowed;
  if (sched_getaffinity(0, sizeof(allowed), &allowed)) throw std::runtime_error("sched_getaffinity failed");
  std::vector<int> cpus;
  for (int i = 0; i < CPU_SETSIZE; ++i) if (CPU_ISSET(i, &allowed)) cpus.push_back(i);
  if (threads > cpus.size()) throw std::invalid_argument("workers exceed CPUs in affinity mask");

  // An extra row makes the last block and its bitmap deliberately unaligned.

  // Only DEFLATE-consuming modes need pre-compressed input; everything else scans raw bytes.
  const bool compressed_mode = mode == Mode::Decompress || mode == Mode::Fused ||
                                mode == Mode::SplitSW || mode == Mode::SplitHW;
  const auto blocks = MakeBlocks(bytes + 4, block, compressed_mode, profile == "clustered");
  if (threads > blocks.size()) throw std::invalid_argument("workers exceed number of blocks");
  if (compressed_mode && mode != Mode::Decompress) {
    auto bad = blocks.front();
    bad.input.resize(bad.input.size() / 2);
    bool rejected = false;
    Worker check(mode, depth, block, false);
    try {
      check.Pass(std::span(&bad, 1), true);
    } catch (const std::runtime_error& e) {
      std::cerr << name << " truncation check: " << e.what() << '\n';
      rejected = true;
    }
    if (!rejected) throw std::runtime_error("truncated DEFLATE block was not rejected");
  }
  struct Shard {
    std::span<const Block> blocks;
    std::uint64_t logical = 0, input = 0;
  };
  std::vector<Shard> shards;
  std::vector<std::unique_ptr<Worker>> workers;
  for (std::size_t i = 0; i < threads; ++i) {
    const auto begin = i * blocks.size() / threads;
    const auto end = (i + 1) * blocks.size() / threads;
    Shard shard{std::span(blocks).subspan(begin, end - begin)};
    for (const auto& b : shard.blocks) {
      shard.logical += b.rows * 4;
      shard.input += b.input.size();
    }
    shards.push_back(shard);
    workers.push_back(std::make_unique<Worker>(mode, depth, block, soft));
    workers.back()->Pass(shard.blocks, true);
  }

  auto run_window = [&](std::chrono::seconds duration, std::size_t repeat) {
    std::vector<std::future<std::uint64_t>> results;
    std::uint64_t busy_before = 0;
    for (const auto& worker : workers) busy_before += worker->busy();
    const auto cpu_start = CpuSeconds();
    const auto start = Clock::now();
    const auto until = start + duration;
    for (std::size_t i = 0; i < threads; ++i) {
      results.push_back(std::async(std::launch::async, [&, i] {
        cpu_set_t affinity;
        CPU_ZERO(&affinity);
        CPU_SET(cpus[i], &affinity);
        if (sched_setaffinity(0, sizeof(affinity), &affinity)) throw std::runtime_error("setting worker CPU failed");
        std::uint64_t passes = 0;
        do {
          workers[i]->Pass(shards[i].blocks, false);
          ++passes;
        } while (Clock::now() < until);
        return passes;
      }));
    }
    std::uint64_t input = 0, logical = 0, busy = 0;
    for (std::size_t i = 0; i < threads; ++i) {
      const auto passes = results[i].get();
      input += passes * shards[i].input;
      logical += passes * shards[i].logical;
      busy += workers[i]->busy();
    }
    const auto wall = std::chrono::duration<double>(Clock::now() - start).count();
    const auto cpu = CpuSeconds() - cpu_start;
    if (repeat) {
      for (std::size_t i = 0; i < threads; ++i) workers[i]->Pass(shards[i].blocks, true);
      std::cout << "{\"mode\":\"" << name << "\",\"profile\":\"" << profile << "\",\"dataset_bytes\":" << bytes + 4
                << ",\"block_bytes\":" << block << ",\"depth\":" << depth << ",\"workers\":" << threads
                << ",\"repeat\":" << repeat << ",\"wall_sec\":" << wall << ",\"cpu_sec\":" << cpu
                << ",\"input_bytes\":" << input << ",\"logical_bytes\":" << logical
                << ",\"input_gbps\":" << input / wall / 1e9 << ",\"logical_gbps\":" << logical / wall / 1e9
                << ",\"cpu_sec_per_tb\":" << cpu * 1e12 / logical << ",\"compression_ratio\":"
                << static_cast<double>(logical) / input << ",\"queue_busy\":" << busy - busy_before
                << ",\"affinity_cpus\":[" << CpuListJson(cpus) << "]"
                << ",\"verification\":\"" << (mode == Mode::Crc64 ? "repeatability" : "reference")
                << "\",\"verified\":" << (mode == Mode::Crc64 ? "false" : "true") << "}\n"
                << std::flush;
    }
  };
  if (warmup.count()) run_window(warmup, 0);
  for (std::size_t i = 1; i <= repeats; ++i) run_window(seconds, i);
}
}

int main(int argc, char** argv) {
  try {
    if (argc >= 2 && std::strcmp(argv[1], "field") == 0)
      FieldRun(argc, argv);
    else
      Run(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << '\n';
    return 1;
  }
}
