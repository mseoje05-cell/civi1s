// A system kept in a file of another system's Data volume ("/chosen/darwin-file"): pairs of u32, the file's runs of 4096-byte blocks as
// they lie in the darwin partition (first block from the partition's start, count). The file is laid out as a darwin partition is, and
// stands for it at LBA kFileLba, where the device has none; hostRead4k and hostWrite4k take each block to its place. The other system
// must not be running, and must not have moved the file since the table was made (ios17/tools/).
constexpr uint64_t kFileLba = 0x80000000ULL;
struct FileRun { uint32_t at, first, blocks; };      // place in the file, LBA, length
struct FilePhysSpan { uint64_t first, blocks; };
static FileRun *gFileRun;
static uint32_t gFileRuns, gFileBlocks;
static uint64_t gFilePartFirst, gFilePartLast;
static bool gFileWritable = false;

static bool filePhysValid (uint64_t first, uint32_t blocks)
{
  return gFileRuns && blocks && first > gFilePartFirst && first <= gFilePartLast &&
         blocks <= gFilePartLast - first + 1;
}

static void fileSortSpans (FilePhysSpan *a, uint32_t n)
{
  auto sift = [a] (uint32_t start, uint32_t end) {
    uint32_t root = start;
    while (root * 2 + 1 < end) {
      uint32_t child = root * 2 + 1;
      if (child + 1 < end && a[child].first < a[child + 1].first) ++child;
      if (a[root].first >= a[child].first) break;
      FilePhysSpan tmp = a[root];
      a[root] = a[child];
      a[child] = tmp;
      root = child;
    }
  };
  if (n < 2) return;
  for (uint32_t i = n / 2; i > 0; --i) sift (i - 1, n);
  for (uint32_t end = n; end > 1; --end) {
    FilePhysSpan tmp = a[0];
    a[0] = a[end - 1];
    a[end - 1] = tmp;
    sift (0, end - 1);
  }
}

// Writable file-mode requires explicit offline simulated-disk opt-in; real hardware
// cannot prove exclusive block ownership against the host APFS volume.
static bool fileWritableAllowed (void)
{
  uint32_t optIn = 0;
  if (!PE_parse_boot_argn ("darwin-file-writable", &optIn, sizeof (optIn)) || optIn != 1) {
    return false;
  }
  bool simulated = false;
  IORegistryEntry *psci = IORegistryEntry::fromPath ("/psci", gIODTPlane);
  if (psci) {
    OSData *method = OSDynamicCast (OSData, psci->getProperty ("method"));
    if (method && method->getLength () >= 3 && !memcmp (method->getBytesNoCopy (), "hvc", 3)) {
      simulated = true;
    }
    psci->release ();
  }
  return simulated;
}

// The run of the device behind a block of the file: its LBA, and how many of `blocks` it holds. An LBA of the device stays.
static bool filePiece (uint64_t lba, uint32_t blocks, uint64_t *first, uint32_t *length)
{
  *first = lba;
  *length = blocks;
  if (!gFileRuns || lba < kFileLba) return true;
  if (!blocks) return false;
  uint64_t at = lba - kFileLba;
  if (at >= gFileBlocks || blocks > gFileBlocks - at) return false;
  uint32_t low = 0, high = gFileRuns;
  while (high - low > 1) {
    uint32_t middle = (low + high) / 2;
    if (gFileRun[middle].at <= at) low = middle; else high = middle;
  }
  uint32_t into = static_cast<uint32_t> (at) - gFileRun[low].at, left = gFileRun[low].blocks - into;
  *first = gFileRun[low].first + into;
  if (left < blocks) *length = left;
  return filePhysValid (*first, *length);
}

// Takes the table over once, for the partition [first, last]. False only when there is one and it is not usable.
static bool fileOpen (uint64_t first, uint64_t last)
{
  if (gFileRuns) return true;
  IORegistryEntry *chosen = IORegistryEntry::fromPath ("/chosen", gIODTPlane);
  OSData *table = chosen ? OSDynamicCast (OSData, chosen->getProperty ("darwin-file")) : nullptr;
  bool ok = !table;
  if (table) {
    const uint32_t bytes = table->getLength ();
    const uint32_t runs = (bytes && !(bytes & 7)) ? bytes / 8 : 0;
    const uint64_t partBlocks = last >= first ? last - first + 1 : 0;
    const uint32_t *pair = static_cast<const uint32_t *> (table->getBytesNoCopy ());
    FileRun *run = pair && runs && runs <= 65536 && partBlocks > 1 ?
        static_cast<FileRun *> (IOMalloc (runs * sizeof (FileRun))) : nullptr;
    FilePhysSpan *sorted = run ? static_cast<FilePhysSpan *> (IOMalloc (runs * sizeof (FilePhysSpan))) : nullptr;
    uint64_t total = 0;
    ok = run != nullptr && sorted != nullptr;
    for (uint32_t i = 0; ok && i < runs; ++i) {
      uint64_t begin = pair[2 * i], count = pair[2 * i + 1];
      ok = begin && count && begin <= partBlocks && count <= partBlocks - begin &&
           first <= 0xffffffffULL - begin && count <= 0xffffffffULL - (first + begin) &&
           total + count <= 0x7fffffffULL - 1;
      if (!ok) break;
      const uint64_t phys = first + begin;
      run[i] = { static_cast<uint32_t> (total), static_cast<uint32_t> (phys), static_cast<uint32_t> (count) };
      sorted[i] = { phys, count };
      total += count;
    }
    if (ok) {
      fileSortSpans (sorted, runs);
      for (uint32_t i = 1; i < runs; ++i) {
        if (sorted[i - 1].first + sorted[i - 1].blocks > sorted[i].first) {
          IOLog ("NativeUfs: darwin-file table has overlapping physical runs\n");
          ok = false;
          break;
        }
      }
    }
    if (sorted) IOFree (sorted, runs * sizeof (FilePhysSpan));
    uint32_t persist = 0, log = 0;
    PE_parse_boot_argn ("sheng-data-persist", &persist, sizeof (persist));
    PE_parse_boot_argn ("sheng-log", &log, sizeof (log));
    const bool writable = fileWritableAllowed ();
    if (ok && (persist == 2 || log == 1) && !writable) {
      IOLog ("NativeUfs: refusing writable darwin-file mode without verified exclusive block ownership\n");
      ok = false;
    }
    if (ok) {
      gFileRun = run;
      gFileBlocks = static_cast<uint32_t> (total);
      gFileRuns = runs;
      gFilePartFirst = first;
      gFilePartLast = last;
      gFileWritable = writable;
      IOLog ("NativeUfs: the system is in a file: %u blocks in %u runs (%s)\n",
             gFileBlocks, gFileRuns, writable ? "writable-simulated" : "read-only");
    } else if (run) {
      IOFree (run, runs * sizeof (FileRun));
    }
  }
  if (chosen) chosen->release ();
  return ok;
}
