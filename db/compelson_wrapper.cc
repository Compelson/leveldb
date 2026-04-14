#include "leveldb/compelson_wrapper.h"

#include "db/dbformat.h"
#include "db/log_reader.h"
#include "db/write_batch_internal.h"
#include <map>

#include "leveldb/env.h"
#include "leveldb/table.h"
#include "leveldb/write_batch.h"

namespace leveldb_compelson {

#define RETURN_FALSE_IF_ERROR(status)    \
  do {                                   \
    const leveldb::Status s_ = (status); \
    if (!s_.ok()) {                      \
      (error_message) = s_.ToString();   \
      return false;                      \
    }                                    \
  } while (false)

// represents LevelDB database operation
class Operation {
 public:
  // Put operation (key + value)
  Operation(leveldb::SequenceNumber sequence_number, std::string key,
            std::string value)
      : sequence_number_(sequence_number),
        key_(std::move(key)),
        value_(std::move(value)),
        has_value_(true) {}

  // Delete operation (key only)
  Operation(leveldb::SequenceNumber sequence_number, std::string key)
      : sequence_number_(sequence_number),
        key_(std::move(key)),
        has_value_(false) {}

  leveldb::SequenceNumber SequenceNumber() const noexcept {
    return sequence_number_;
  }

  bool IsPut() const noexcept { return has_value_; }

  bool operator>(const Operation& that) const noexcept {
    return sequence_number_ > that.sequence_number_;
  }

  const std::string& Key() const noexcept { return key_; }

  const std::string& Value() const { return value_; }

 private:
  leveldb::SequenceNumber sequence_number_;
  std::string key_;
  std::string value_;
  bool has_value_;
};

// Each operation in LevelDB has its own sequence number representing
// the time the operation was performed. Operations must be applied in
// sequence number order to reconstruct the correct database state.
using OperationPriorityQueue =
    std::priority_queue<Operation, std::deque<Operation>,
                        std::greater<Operation>>;

// Reads a LevelDB .ldb table file and populates the operation queue.
bool ReadTable(const std::string& filename,
               OperationPriorityQueue& operation_queue,
               std::string& error_message) {
  // Resolve file size and open the file for random access.
  leveldb::Env* env = leveldb::Env::Default();
  uint64_t file_size;
  RETURN_FALSE_IF_ERROR(env->GetFileSize(filename, &file_size));

  leveldb::RandomAccessFile* file = nullptr;
  RETURN_FALSE_IF_ERROR(env->NewRandomAccessFile(filename, &file));

  // Open the table from the file.
  leveldb::Table* table = nullptr;
  leveldb::Options options;
  RETURN_FALSE_IF_ERROR(leveldb::Table::Open(options, file, file_size, &table));

  // Iterate through all records in the table.
  leveldb::Iterator* it = table->NewIterator(leveldb::ReadOptions());
  it->SeekToFirst();
  RETURN_FALSE_IF_ERROR(it->status());

  for (; it->Valid(); it->Next()) {
    leveldb::ParsedInternalKey parsed;
    const leveldb::Slice key = it->key();

    if (!leveldb::ParseInternalKey(key, &parsed)) {
      continue;
    }

    switch (parsed.type) {
      case leveldb::kTypeValue:
        operation_queue.emplace(parsed.sequence, parsed.user_key.ToString(),
                                it->value().ToString());
        break;
      case leveldb::kTypeDeletion:
        operation_queue.emplace(parsed.sequence, parsed.user_key.ToString());
        break;
      default:
        break;
    }
  }

  delete it;
  delete table;
  delete file;

  return true;
}

// Receives operations from the LevelDB library when reading a log file.
class OperationHandler : public leveldb::WriteBatch::Handler {
 public:
  OperationHandler(OperationPriorityQueue& operation_queue,
                   const leveldb::SequenceNumber& sequence_number)
      : operation_queue_(operation_queue), sequence_number_(sequence_number) {}

  void Put(const leveldb::Slice& key, const leveldb::Slice& value) override {
    operation_queue_.emplace(sequence_number_, key.ToString(),
                             value.ToString());
  }

  void Delete(const leveldb::Slice& key) override {
    operation_queue_.emplace(sequence_number_, key.ToString());
  }

 private:
  OperationPriorityQueue& operation_queue_;
  const leveldb::SequenceNumber& sequence_number_;
};

// Reads a LevelDB .log file and populates the operation queue.
bool ReadLog(const std::string& filename,
             OperationPriorityQueue& operation_queue,
             std::string& error_message) {
  leveldb::Env* env = leveldb::Env::Default();

  // Resolve file size and open the file for sequential access.
  uint64_t file_size;
  RETURN_FALSE_IF_ERROR(env->GetFileSize(filename, &file_size));

  leveldb::SequentialFile* file = nullptr;
  RETURN_FALSE_IF_ERROR(env->NewSequentialFile(filename, &file));

  // The reader takes ownership of nothing — file lifetime is manual.
  leveldb::log::Reader reader(file, nullptr, /*checksum=*/false,
                              /*initial_offset=*/0);

  leveldb::SequenceNumber sequence;
  OperationHandler operation_handler(operation_queue, sequence);

  leveldb::Slice record;
  std::string scratch;
  while (reader.ReadRecord(&record, &scratch)) {
    leveldb::WriteBatch batch;
    leveldb::WriteBatchInternal::SetContents(&batch, record);
    sequence = leveldb::WriteBatchInternal::Sequence(&batch);
    RETURN_FALSE_IF_ERROR(batch.Iterate(&operation_handler));
  }

  delete file;

  return true;
}

// A record that has not yet been deleted or overwritten.
struct ActiveRecord {
  ActiveRecord(leveldb::SequenceNumber sequence_number, std::string value)
      : sequence_number(sequence_number), value(std::move(value)) {}

  leveldb::SequenceNumber sequence_number;
  std::string value;
};

// Reads all .ldb table files and .log files from the given database directory.
// All operations are sorted by sequence number and applied in order to
// reconstruct the current database state.
// Returns false and sets error_message if any error occurs.
bool ExtractDatabase(const std::string& db_path,
                     std::queue<DatabaseRecord>& db_records,
                     std::string& error_message) noexcept {
  error_message.clear();
  // Verify the database directory exists.
  leveldb::Env* env = leveldb::Env::Default();
  if (!env->FileExists(db_path)) {
    error_message = "Database directory not found: " + db_path;
    return false;
  }

  // Collect and sort all operations from .log and .ldb files.
  OperationPriorityQueue operation_queue;
  std::vector<std::string> children;
  RETURN_FALSE_IF_ERROR(env->GetChildren(db_path, &children));

  for (const std::string& filename : children) {
    const std::string filepath = db_path + "/" + filename;
    const std::string::size_type dot_pos = filename.rfind('.');
    if (dot_pos == std::string::npos) continue;

    const std::string extension = filename.substr(dot_pos + 1);
    if (extension == "log") {
      if (!ReadLog(filepath, operation_queue, error_message)) {
        return false;
      }
    } else if (extension == "ldb") {
      if (!ReadTable(filepath, operation_queue, error_message)) {
        return false;
      }
    }
  }

  // Apply all operations in sequence number order to reconstruct db state.
  // Maps each live key to its current value and the sequence number of the
  // operation that last wrote it.
  std::map<std::string, ActiveRecord> active_records;

  while (!operation_queue.empty()) {
    const Operation& operation = operation_queue.top();
    const std::string& key = operation.Key();
    const leveldb::SequenceNumber sequence_number = operation.SequenceNumber();
    auto found = active_records.find(key);

    if (operation.IsPut()) {
      if (found != active_records.end()) {
        // Add the overwritten record, then update the active entry.
        db_records.emplace(key, found->second.value,
                           DatabaseRecord::RecordType::OVERWRITTEN);
        found->second.sequence_number = sequence_number;
        found->second.value = operation.Value();
      } else {
        active_records.emplace(
            key, ActiveRecord{sequence_number, operation.Value()});
      }
    } else {
      if (found != active_records.end()) {
        // Add the deleted record and remove it from the active map.
        db_records.emplace(key, found->second.value,
                           DatabaseRecord::RecordType::DELETED);
        active_records.erase(found);
      } else {
        // Delete with no preceding Put.
        db_records.emplace(key, DatabaseRecord::RecordType::ONLYDELETED);
      }
    }

    operation_queue.pop();
  }

  // All remaining active records were never overwritten or deleted.
  for (const auto& entry : active_records) {
    db_records.emplace(entry.first, entry.second.value,
                       DatabaseRecord::RecordType::ALIVE);
  }

  return true;
}

}  // namespace leveldb_compelson