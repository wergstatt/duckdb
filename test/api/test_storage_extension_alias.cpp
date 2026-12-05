#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/catalog/duck_catalog.hpp"

using namespace duckdb;

// Test to see if extensions can be loaded with their normal name and aliases.

struct DummyStorageExtension : StorageExtension {
	DummyStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			return make_uniq_base<Catalog, DuckCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

TEST_CASE("Test storage extension lookup full-name", "[api]") {
	DBConfig config;

	// Register a storage extension under its CANONICAL name "sqlite_scanner"
	// This mimics how the real sqlite_scanner extension registers itself
	// There is a hard-coded alias "sqlite" for "sqlite_scanner"
	StorageExtension::Register(config, "sqlite_scanner", make_shared_ptr<DummyStorageExtension>());

	DuckDB db(nullptr, &config);
	Connection con(db);

	// this works since it is the full name
	auto query = string("ATTACH ':memory:' AS db1 (TYPE SQLITE_SCANNER)");
	auto result = con.Query(query);
	if (result->HasError()) {
		FAIL("Query failed even though sqlite_scanner is registered."
		     "Query: " +
		     query + "\n" + "Error: " + result->GetError());
	}
}

TEST_CASE("Test storage extension lookup alias", "[api]") {
	DBConfig config;

	// Register a storage extension under its CANONICAL name "sqlite_scanner"
	// This mimics how the real sqlite_scanner extension registers itself
	// there is a hard-coded alias "sqlite" for "sqlite_scanner"
	StorageExtension::Register(config, "sqlite_scanner", make_shared_ptr<DummyStorageExtension>());

	DuckDB db(nullptr, &config);
	Connection con(db);

	// Without ApplyExtensionAlias in database_manager.cpp,
	// this fails with an error about not finding the extension
	auto query = string("ATTACH ':memory:' AS db1 (TYPE SQLITE)");
	auto result = con.Query(query);
	if (result->HasError()) {
		FAIL("Query failed even though sqlite_scanner is registered.\n"
		     "Query: " +
		     query + "\n" + "Error: " + result->GetError());
	}
}

static optional_ptr<RegisteredStorageExtension> FindRegistration(vector<RegisteredStorageExtension> &listed,
                                                                 const string &name) {
	for (auto &entry : listed) {
		if (entry.name == name) {
			return &entry;
		}
	}
	return nullptr;
}

TEST_CASE("Storage extension registrations keep per-registration attribution", "[api]") {
	DuckDB db(nullptr);
	auto &manager = ExtensionCallbackManager::Get(*db.instance);

	// one shared storage object, registered under two names with different provenance
	auto shared_storage = make_shared_ptr<DummyStorageExtension>();
	manager.Register("storage_a", shared_storage, "ext_one");
	auto snapshot = manager.GetStorageExtensions();
	auto entry = FindRegistration(snapshot, "storage_a");
	REQUIRE(entry);
	REQUIRE(entry->extension_name == "ext_one");
	REQUIRE(!entry->internal);
	REQUIRE(entry->has_attach);
	REQUIRE(entry->has_create_transaction_manager);

	manager.Register("storage_b", shared_storage, "ext_two");
	// the first registration keeps its attribution, as does the older snapshot
	auto listed = manager.GetStorageExtensions();
	REQUIRE(FindRegistration(listed, "storage_a")->extension_name == "ext_one");
	REQUIRE(FindRegistration(listed, "storage_b")->extension_name == "ext_two");
	REQUIRE(FindRegistration(snapshot, "storage_a")->extension_name == "ext_one");
	// both names resolve to the same shared implementation
	REQUIRE(manager.FindStorageExtension("storage_a").get() == shared_storage.get());
	REQUIRE(manager.FindStorageExtension("storage_b").get() == shared_storage.get());

	// a direct registration carries no loader provenance
	manager.Register("storage_direct", shared_storage);
	listed = manager.GetStorageExtensions();
	entry = FindRegistration(listed, "storage_direct");
	REQUIRE(entry);
	REQUIRE(entry->extension_name.empty());
	REQUIRE(!entry->internal);

	// re-registering a name replaces the whole record, leaving other registrations alone
	manager.Register("storage_a", make_shared_ptr<DummyStorageExtension>(), "ext_three");
	listed = manager.GetStorageExtensions();
	REQUIRE(FindRegistration(listed, "storage_a")->extension_name == "ext_three");
	REQUIRE(FindRegistration(listed, "storage_b")->extension_name == "ext_two");

	// a null registration resolves to nothing and is not listed
	manager.Register("storage_null", shared_ptr<StorageExtension>());
	REQUIRE(!manager.FindStorageExtension("storage_null"));
	listed = manager.GetStorageExtensions();
	REQUIRE(!FindRegistration(listed, "storage_null"));
}

namespace {

class FailingCommitTransactionManager : public DuckTransactionManager {
public:
	explicit FailingCommitTransactionManager(AttachedDatabase &db) : DuckTransactionManager(db) {
	}

	ErrorData CommitTransaction(ClientContext &context, Transaction &transaction) override {
		RollbackTransaction(context, transaction);
		unordered_map<string, string> extra_info {{"sqlstate", "40001"}};
		return ErrorData(Exception(extra_info, ExceptionType::INVALID, "could not serialize access"));
	}
};

struct FailingCommitStorageExtension : StorageExtension {
	FailingCommitStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &, AttachOptions &) -> unique_ptr<Catalog> {
			return make_uniq_base<Catalog, DuckCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<FailingCommitTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("Test commit preserves error extra_info", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "failing_commit_ext", make_shared_ptr<FailingCommitStorageExtension>());

	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS db1 (TYPE failing_commit_ext)"));

	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE db1.t (i INTEGER)"));
	auto res = con.Query("COMMIT");
	REQUIRE(res->HasError());
	auto &error = res->GetErrorObject();
	REQUIRE(error.Type() == ExceptionType::TRANSACTION);
	auto sqlstate = error.ExtraInfo().find("sqlstate");
	REQUIRE(sqlstate != error.ExtraInfo().end());
	REQUIRE(sqlstate->second == "40001");

	REQUIRE_NO_FAIL(con.Query("SET errors_as_json = true"));
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE db1.t2 (i INTEGER)"));
	auto json_res = con.Query("COMMIT");
	REQUIRE(json_res->HasError());
	REQUIRE(StringUtil::Contains(json_res->GetError(), "\"sqlstate\""));
	REQUIRE(StringUtil::Contains(json_res->GetError(), "\"40001\""));
}
