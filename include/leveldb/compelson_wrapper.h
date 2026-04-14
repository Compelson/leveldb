#ifndef STORAGE_LEVELDB_INCLUDE_COMPELSON_WRAPPER_H_
#define STORAGE_LEVELDB_INCLUDE_COMPELSON_WRAPPER_H_

#include <queue>
#include <string>

namespace leveldb_compelson {

class DatabaseRecord {
 public:
  enum class RecordType {
    ALIVE,        // value still existing in the database
    OVERWRITTEN,  // value was overwritten
    DELETED,      // value was deleted
    ONLYDELETED,  // value was deleted, but there was no put operation
  };

  DatabaseRecord(std::string key, std::string value, RecordType type)
      : key_(std::move(key)),
        has_value_(true),
        value_(std::move(value)),
        type_(type) {}

  DatabaseRecord(std::string key, RecordType type)
      : key_(std::move(key)), has_value_(false), type_(type) {}

  bool operator<(const DatabaseRecord& that) const noexcept {
    return key_ < that.key_;
  }

  const std::string& Key() const { return key_; }

  bool HasValue() const { return has_value_; }

  const std::string& Value() const { return value_; }

  RecordType Type() const { return type_; }

 private:
  std::string key_;
  bool has_value_;
  std::string value_;
  RecordType type_;
};

bool ExtractDatabase(const std::string& db_path,
                     std::queue<DatabaseRecord>& db_records,
                     std::string& error_message) noexcept;

}  // namespace leveldb_compelson

#endif  // STORAGE_LEVELDB_INCLUDE_COMPELSON_WRAPPER_H_
