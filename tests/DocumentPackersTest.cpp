#include <gtest/gtest.h>

#include "core/AdfWrapper.h"
#include "core/DocumentPackers.h"

#include <functional>
#include <string>
#include <vector>

using namespace adm::core;

namespace {

constexpr uint32_t kGeneration = 1;

FileNode FileAt(int32_t number)
{
    FileNode node{};
    node.isDir = false;
    node.startSector = number;
    return node;
}

// A host file as HostPackerPass reads it: counts the reads
struct HostFile
{
    std::vector<uint8_t> content;
    int reads = 0;

    std::function<bool(std::vector<uint8_t>&)> Reader()
    {
        return [this](std::vector<uint8_t>& out) {
            ++reads;
            out = content;
            return true;
        };
    }
};

// What an identify job does with its files when it lands (Application::StartPackerJobs)
void Identify(PackerCache& cache, const std::vector<PendingPackerFile>& files,
              const std::string& packer)
{
    for (const auto& f : files) {
        FilePackerInfo info;
        info.hash = f.hash;
        info.size = static_cast<uint32_t>(f.bytes->size());
        info.identify.status = "crunched";
        info.identify.packer = packer;
        cache.files[f.header] = std::move(info);
    }
}

// One build of a host folder's tree with a single file in it
void Build(PackerCache& cache, HostFile& file, const std::string& path, int32_t number,
           int64_t modified, FileNode* out = nullptr, uint32_t generation = kGeneration)
{
    HostPackerPass pass(cache, generation);
    auto node = FileAt(number);
    pass.VisitPacker(node, pass.Facts(path, file.content.size(), modified), file.Reader());
    if (out)
        *out = node;
}

} // namespace

// APP-13: a host folder's tree is built again whenever the folder changes, and it used to read
// and hash every file under 2 MB each time
TEST(DocumentPackersTest, UnchangedEntryIsNotReread)
{
    PackerCache cache;
    HostFile prog{{0x00, 0x00, 0x03, 0xF3, 'P', 'P', '2', '0'}};
    Build(cache, prog, "C/prog", 1, 100);
    EXPECT_EQ(prog.reads, 1);
    ASSERT_EQ(cache.pending.size(), 1u);
    Identify(cache, cache.pending, "PowerPacker 2.0");
    cache.pending.clear();

    // The tree is built again (another file changed): named with no read
    FileNode node;
    Build(cache, prog, "C/prog", 1, 100, &node);
    EXPECT_EQ(prog.reads, 1);
    EXPECT_EQ(node.packer, "PowerPacker 2.0");
    EXPECT_TRUE(cache.pending.empty());

    // An entry added ahead of it gives it another number: still no read
    Build(cache, prog, "C/prog", 2, 100, &node);
    EXPECT_EQ(prog.reads, 1);
    EXPECT_EQ(node.packer, "PowerPacker 2.0");
    ASSERT_NE(cache.Find(2), nullptr);
    EXPECT_EQ(cache.Find(1), nullptr) << "the number it had went with the last build";
    EXPECT_FALSE(cache.hostRebuildDue);

    // A new modification time is a changed file: read again (the same bytes, so not queued)
    Build(cache, prog, "C/prog", 2, 200, &node);
    EXPECT_EQ(prog.reads, 2);
    EXPECT_EQ(node.packer, "PowerPacker 2.0");
    EXPECT_TRUE(cache.pending.empty());

    // New bytes: read, and queued for xfd-native
    prog.content.push_back(0x42);
    Build(cache, prog, "C/prog", 2, 300, &node);
    EXPECT_EQ(prog.reads, 3);
    EXPECT_TRUE(node.packer.empty());
    ASSERT_EQ(cache.pending.size(), 1u);
    EXPECT_EQ(cache.pending[0].header, 2u);
}

TEST(DocumentPackersTest, TheDataTypeIsKeptWhileTheFileIsUnchanged)
{
    PackerCache cache;
    {
        HostPackerPass pass(cache, kGeneration);
        auto& facts = pass.Facts("pic", 10, 5);
        EXPECT_FALSE(facts.typed);
        facts.typed = true;
        facts.dataType = "IFF ILBM Picture";
        facts.dataTypeGroup = "Image";
    }
    {
        HostPackerPass pass(cache, kGeneration);
        const auto& facts = pass.Facts("pic", 10, 5);
        EXPECT_TRUE(facts.typed);
        EXPECT_EQ(facts.dataType, "IFF ILBM Picture");
    }
    {
        HostPackerPass pass(cache, kGeneration);
        const auto& facts = pass.Facts("pic", 11, 5);
        EXPECT_FALSE(facts.typed);
        EXPECT_TRUE(facts.dataType.empty());
    }
}

TEST(DocumentPackersTest, AFileGoneFromTheFolderIsForgotten)
{
    PackerCache cache;
    HostFile a{{1, 2, 3}};
    HostFile b{{4, 5, 6, 7}};
    {
        HostPackerPass pass(cache, kGeneration);
        auto nodeA = FileAt(1);
        auto nodeB = FileAt(2);
        pass.VisitPacker(nodeA, pass.Facts("a", 3, 1), a.Reader());
        pass.VisitPacker(nodeB, pass.Facts("b", 4, 1), b.Reader());
    }
    Identify(cache, cache.pending, "Imploder");
    cache.pending.clear();
    EXPECT_EQ(cache.files.size(), 2u);

    Build(cache, a, "a", 1, 1);
    EXPECT_EQ(a.reads, 1);
    EXPECT_EQ(cache.hostFiles.size(), 1u);
    EXPECT_EQ(cache.files.size(), 1u);
}

TEST(DocumentPackersTest, AFileTheIdentifyJobHoldsIsNotReadAgain)
{
    PackerCache cache;
    HostFile prog{{9, 8, 7, 6, 5}};
    Build(cache, prog, "prog", 1, 100);
    // Application::StartPackerJobs takes the queue for the job
    const auto job = std::move(cache.pending);
    cache.pending.clear();
    cache.identifying = true;

    // The folder changes while the job runs: the file is left to the build after it
    Build(cache, prog, "prog", 1, 100);
    EXPECT_EQ(prog.reads, 1);
    EXPECT_TRUE(cache.pending.empty());
    EXPECT_TRUE(cache.hostRebuildDue);

    // The job lands; the build that follows names it, still without a read
    Identify(cache, job, "Crunch-Mania");
    cache.identifying = false;
    FileNode node;
    Build(cache, prog, "prog", 1, 100, &node);
    EXPECT_EQ(prog.reads, 1);
    EXPECT_EQ(node.packer, "Crunch-Mania");
    EXPECT_FALSE(cache.hostRebuildDue);
}

TEST(DocumentPackersTest, OtherToolsNameTheFilesAgain)
{
    PackerCache cache;
    HostFile prog{{1, 1, 2, 3, 5, 8}};
    Build(cache, prog, "prog", 1, 100);
    Identify(cache, cache.pending, "PowerPacker 4.0");
    cache.pending.clear();

    // xfd-native was replaced (a new generation): what the old one said is dropped
    FileNode node;
    Build(cache, prog, "prog", 1, 100, &node, kGeneration + 1);
    EXPECT_TRUE(node.packer.empty());
    EXPECT_EQ(prog.reads, 2);
    EXPECT_EQ(cache.pending.size(), 1u);
}
