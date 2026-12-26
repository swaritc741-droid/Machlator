// Part of frameworks_core.cpp, after frameworks_app_extra.inl (its helpers): CloudKit on a Mac where nobody is signed in to
// iCloud. Registered with the application extras.
//
// Found with Angry Birds Reloaded (Unity, a plug-in of its own over CloudKit; issue 123): the game waits for the account's
// status before its menu. The classes were placeholders that answered nil and called nobody back, so it waited for good. Now
// the status is "no account" and every request ends with "not authenticated", as on a Mac: a game goes on without the
// cloud. The values a game makes on the way (a record, its name, a zone, a query) keep what they are given.
namespace {

constexpr int64_t kCloudNoAccount = 3;         // CKAccountStatusNoAccount
constexpr int64_t kCloudNotAuthenticated = 9;  // CKErrorNotAuthenticated

// CKRecordID (name, zone), CKRecordZoneID (name, owner), CKRecordZone (its id), CKRecord (type, id, values), CKQuery (type,
// predicate), CKContainer (identifier), CKDatabase (container). Every field is retained.
struct CloudValue : objc::ObjcObject {
    void* first = nullptr;
    void* second = nullptr;
    void* values = nullptr;
    ~CloudValue() {
        for (void* o : {first, second, values}) release_any(o);
    }
};
CloudValue* cloud_set(CloudValue* v, void* first, void* second) {
    if (!v) return v;
    retain_any(first);
    retain_any(second);
    release_any(std::exchange(v->first, first));
    release_any(std::exchange(v->second, second));
    return v;
}
CloudValue* cloud_new(const char* cls, void* first, void* second) {
    return cloud_set(objc::make_object<CloudValue>(objc::lookup_class(cls)), first, second);
}
void* cloud_first(CloudValue* v, objc::SEL) { return v ? v->first : nullptr; }
void* cloud_second(CloudValue* v, objc::SEL) { return v ? v->second : nullptr; }

// CKErrorNotAuthenticated, owned by the caller.
void* cloud_error() {
    static void* const s_domain = framework_string_constant("CKErrorDomain");
    auto* info = new_dict();
    info->kv["NSLocalizedDescription"] = make_nsstring("This request requires an authenticated account");
    return make_error(s_domain, kCloudNotAuthenticated, info);
}
// CloudKit answers on a queue of its own: a caller that waits for the answer on the main thread gets it.
void cloud_later(std::function<void()> fn) {
    darwin_dispatch_async_f(darwin_dispatch_get_global_queue(0, 0), new std::function<void()>(std::move(fn)), +[](void* p) {
        objc::AutoreleasePoolScope pool;
        auto* f = static_cast<std::function<void()>*>(p);
        (*f)();
        delete f;
    });
}
void cloud_log(const char* what) {
    MLR_LOGI(kTag, "CloudKit: %s: nobody is signed in to iCloud here, the game is told so", what);
}
// A request's handler: how many answers it takes before the error.
enum class CloudAnswer : uint8_t { kError, kResultError, kTwoResultsError };
void cloud_refuse(void* blk, CloudAnswer kind) {
    void* const error = cloud_error();
    switch (kind) {
        case CloudAnswer::kError: invoke_block(blk, error); break;
        case CloudAnswer::kResultError: invoke_block(blk, static_cast<void*>(nullptr), error); break;
        case CloudAnswer::kTwoResultsError: invoke_block(blk, static_cast<void*>(nullptr), static_cast<void*>(nullptr), error); break;
    }
    release_any(error);
}
void cloud_refuse_later(void* blk, CloudAnswer kind) {
    if (!blk) return;
    void* const copy = darwin_Block_copy(blk);
    cloud_later([copy, kind] {
        cloud_refuse(copy, kind);
        darwin_Block_release(copy);
    });
}

// CKDatabaseOperation and its kinds. NSOperation keeps its state by the object and has its destructor: the blocks here are
// let go when the operation has run.
struct CloudOperation : objc::ObjcObject {
    void* result;  // the block that gets the whole operation's error
    void* completion;
    CloudAnswer kind;
};
template <CloudAnswer Kind>
void cloud_op_result(CloudOperation* op, objc::SEL, void* blk) {
    if (!op) return;
    void* const copy = blk ? darwin_Block_copy(blk) : nullptr;
    op->kind = Kind;
    if (void* old = std::exchange(op->result, copy)) darwin_Block_release(old);
}
void* cloud_op_get_result(CloudOperation* op, objc::SEL) { return op ? op->result : nullptr; }
void cloud_op_main(CloudOperation* op, objc::SEL) {
    if (!op) return;
    cloud_log(objc_class_name(op));
    if (void* blk = std::exchange(op->result, nullptr)) {
        cloud_refuse(blk, op->kind);
        darwin_Block_release(blk);
    }
    if (void* blk = std::exchange(op->completion, nullptr)) {
        invoke_block(blk);
        darwin_Block_release(blk);
    }
}
void cloud_add_operation(void*, objc::SEL, void* op) {
    if (!op) return;
    retain_any(op);
    cloud_later([op] {
        fw_msg<void>(op, "start");
        release_any(op);
    });
}

void register_cloudkit(loader::SymbolResolver& resolver) {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::ObjcObject;
    using objc::SEL;
    ObjcClass* nsobj = objc::lookup_class("NSObject");
    const auto cls = [&](const char* name, ObjcClass* super, size_t size) {
        ObjcClass* c = objc::register_class(name, super, size);
        resolver.register_host_symbol(std::string("_OBJC_CLASS_$_") + name, c);
        resolver.register_host_symbol(std::string("_OBJC_METACLASS_$_") + name, c->isa);
        return c;
    };
#define M(cls, sel, ...) objc::register_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
    const auto value = [&](const char* name) {
        ObjcClass* c = cls(name, nsobj, sizeof(CloudValue));
        CM(c, "alloc", +[](ObjcClass* k, SEL) -> void* { return objc::make_object<CloudValue>(k); });
        return c;
    };

    // --- Values --------------------------------------------------------------------------------------------------
    ObjcClass* zone_id = value("CKRecordZoneID");
    M(zone_id, "initWithZoneName:ownerName:", +[](CloudValue* v, SEL, void* name, void* owner) { return cloud_set(v, name, owner); });
    M(zone_id, "zoneName", &cloud_first);
    M(zone_id, "ownerName", &cloud_second);
    static void* const s_owner = framework_string_constant("__defaultOwner__");
    static void* const s_zone = framework_string_constant("_defaultZone");
    static auto default_zone_id = +[] {
        static void* const s_id = cloud_new("CKRecordZoneID", s_zone, s_owner);
        return s_id;
    };

    ObjcClass* record_id = value("CKRecordID");
    static auto new_name = +[] { return fw_msg(fw_msg(objc::lookup_class("NSUUID"), "UUID"), "UUIDString"); };
    M(record_id, "init", +[](CloudValue* v, SEL) { return cloud_set(v, new_name(), default_zone_id()); });
    M(record_id, "initWithRecordName:", +[](CloudValue* v, SEL, void* name) { return cloud_set(v, name, default_zone_id()); });
    M(record_id, "initWithRecordName:zoneID:", +[](CloudValue* v, SEL, void* name, void* zone) {
        return cloud_set(v, name, zone ? zone : default_zone_id());
    });
    M(record_id, "recordName", &cloud_first);
    M(record_id, "zoneID", &cloud_second);

    ObjcClass* zone = value("CKRecordZone");
    CM(zone, "defaultRecordZone", +[](ObjcClass*, SEL) -> void* { return objc::autorelease_object(cloud_new("CKRecordZone", default_zone_id(), nullptr)); });
    M(zone, "initWithZoneID:", +[](CloudValue* v, SEL, void* id) { return cloud_set(v, id, nullptr); });
    M(zone, "initWithZoneName:", +[](CloudValue* v, SEL, void* name) {
        CloudValue* const id = cloud_new("CKRecordZoneID", name, s_owner);
        cloud_set(v, id, nullptr);
        release_any(id);
        return v;
    });
    M(zone, "zoneID", &cloud_first);

    ObjcClass* record = value("CKRecord");
    static auto record_init = +[](CloudValue* v, void* type, void* id) {
        void* const own = id ? id : fw_msg(fw_msg(objc::lookup_class("CKRecordID"), "alloc"), "init");
        cloud_set(v, type, own);
        if (!id) release_any(own);
        if (v && !v->values) v->values = retain_any(fw_msg(objc::lookup_class("NSMutableDictionary"), "dictionary"));
        return v;
    };
    M(record, "initWithRecordType:", +[](CloudValue* v, SEL, void* type) { return record_init(v, type, nullptr); });
    M(record, "initWithRecordType:recordID:", +[](CloudValue* v, SEL, void* type, void* id) { return record_init(v, type, id); });
    M(record, "initWithRecordType:zoneID:", +[](CloudValue* v, SEL, void* type, void* in) {
        CloudValue* const id = cloud_new("CKRecordID", new_name(), in ? in : default_zone_id());
        record_init(v, type, id);
        release_any(id);
        return v;
    });
    M(record, "recordType", &cloud_first);
    M(record, "recordID", &cloud_second);
    for (const char* s : {"objectForKey:", "objectForKeyedSubscript:"}) {
        M(record, s, +[](CloudValue* v, SEL, void* key) -> void* { return v && key ? fw_msg(v->values, "objectForKey:", key) : nullptr; });
    }
    for (const char* s : {"setObject:forKey:", "setObject:forKeyedSubscript:"}) {
        M(record, s, +[](CloudValue* v, SEL, void* object, void* key) {
            if (!v || !key) return;
            if (object) fw_msg<void>(v->values, "setObject:forKey:", object, key);
            else fw_msg<void>(v->values, "removeObjectForKey:", key);
        });
    }
    M(record, "allKeys", +[](CloudValue* v, SEL) -> void* { return v ? fw_msg(v->values, "allKeys") : nullptr; });
    // Set by the server alone.
    for (const char* s : {"recordChangeTag", "creatorUserRecordID", "creationDate", "lastModifiedUserRecordID", "modificationDate", "share", "parent"}) {
        M(record, s, +[](CloudValue*, SEL) -> void* { return nullptr; });
    }

    ObjcClass* query = value("CKQuery");
    M(query, "initWithRecordType:predicate:", +[](CloudValue* v, SEL, void* type, void* predicate) { return cloud_set(v, type, predicate); });
    M(query, "recordType", &cloud_first);
    M(query, "predicate", &cloud_second);
    M(query, "setSortDescriptors:", +[](CloudValue* v, SEL, void* d) {
        if (v) release_any(std::exchange(v->values, retain_any(d)));
    });
    M(query, "sortDescriptors", +[](CloudValue* v, SEL) -> void* { return v ? v->values : nullptr; });

    // --- Container and databases ---------------------------------------------------------------------------------
    ObjcClass* container = value("CKContainer");
    static auto the_container = +[](void* identifier) {
        static std::mutex mtx;
        static std::map<std::string, CloudValue*> s_containers;  // one for each name, as CloudKit keeps them
        std::lock_guard lock(mtx);
        CloudValue*& c = s_containers[identifier ? cf_string_utf8(identifier) : std::string()];
        if (!c) c = cloud_new("CKContainer", identifier, nullptr);
        return c;
    };
    CM(container, "defaultContainer", +[](ObjcClass*, SEL) { return the_container(nullptr); });
    CM(container, "containerWithIdentifier:", +[](ObjcClass*, SEL, void* identifier) { return the_container(identifier); });
    M(container, "containerIdentifier", &cloud_first);
    M(container, "accountStatusWithCompletionHandler:", +[](CloudValue*, SEL, void* blk) {
        cloud_log("the account's status");
        if (!blk) return;
        void* const copy = darwin_Block_copy(blk);
        cloud_later([copy] {
            invoke_block(copy, kCloudNoAccount, static_cast<void*>(nullptr));
            darwin_Block_release(copy);
        });
    });
    for (const char* s : {"requestApplicationPermission:completionHandler:", "statusForApplicationPermission:completionHandler:"}) {
        M(container, s, +[](CloudValue*, SEL, uint64_t, void* blk) {
            if (!blk) return;
            void* const copy = darwin_Block_copy(blk);
            cloud_later([copy] {
                void* const error = cloud_error();
                invoke_block(copy, int64_t{1} /* CKApplicationPermissionStatusCouldNotComplete */, error);
                release_any(error);
                darwin_Block_release(copy);
            });
        });
    }
    // Requests of one handler, (result, error).
    static auto refuse = +[](CloudValue*, SEL sel, void* blk) {
        cloud_log(sel);
        cloud_refuse_later(blk, CloudAnswer::kResultError);
    };
    static auto refuse_for = +[](CloudValue* v, SEL sel, void*, void* blk) { refuse(v, sel, blk); };
    M(container, "fetchUserRecordIDWithCompletionHandler:", refuse);
    for (const char* s : {"discoverUserIdentityWithEmailAddress:completionHandler:", "discoverUserIdentityWithUserRecordID:completionHandler:",
                          "fetchShareMetadataWithURL:completionHandler:", "acceptShareMetadata:completionHandler:"}) {
        M(container, s, refuse_for);
    }
    M(container, "addOperation:", &cloud_add_operation);

    ObjcClass* database = value("CKDatabase");
    static auto the_database = +[](int64_t scope) {
        static CloudValue* s_databases[4] = {};
        static std::mutex mtx;
        std::lock_guard lock(mtx);
        CloudValue*& d = s_databases[scope & 3];
        if (!d) d = cloud_new("CKDatabase", nullptr, nullptr);
        return d;
    };
    M(container, "publicCloudDatabase", +[](CloudValue*, SEL) { return the_database(1); });
    M(container, "privateCloudDatabase", +[](CloudValue*, SEL) { return the_database(2); });
    M(container, "sharedCloudDatabase", +[](CloudValue*, SEL) { return the_database(3); });
    M(container, "databaseWithDatabaseScope:", +[](CloudValue*, SEL, int64_t scope) { return the_database(scope); });
    M(database, "databaseScope", +[](CloudValue* v, SEL) -> int64_t {
        for (int64_t s = 1; s < 4; ++s) {
            if (the_database(s) == v) return s;
        }
        return 2;
    });
    M(database, "addOperation:", &cloud_add_operation);
    for (const char* s : {"fetchAllRecordZonesWithCompletionHandler:", "fetchAllSubscriptionsWithCompletionHandler:"}) M(database, s, refuse);
    for (const char* s : {"fetchRecordWithID:completionHandler:", "saveRecord:completionHandler:", "deleteRecordWithID:completionHandler:",
                          "fetchRecordZoneWithID:completionHandler:", "saveRecordZone:completionHandler:", "deleteRecordZoneWithID:completionHandler:",
                          "fetchSubscriptionWithID:completionHandler:", "saveSubscription:completionHandler:", "deleteSubscriptionWithID:completionHandler:"}) {
        M(database, s, refuse_for);
    }
    M(database, "performQuery:inZoneWithID:completionHandler:", +[](CloudValue* v, SEL sel, void*, void*, void* blk) { refuse(v, sel, blk); });

    // --- Operations ----------------------------------------------------------------------------------------------
    ObjcClass* op = cls("CKOperation", objc::lookup_class("NSOperation"), sizeof(CloudOperation));
    M(op, "main", &cloud_op_main);
    M(op, "setCompletionBlock:", +[](CloudOperation* o, SEL, void* blk) {
        if (!o) return;
        void* const copy = blk ? darwin_Block_copy(blk) : nullptr;
        if (void* old = std::exchange(o->completion, copy)) darwin_Block_release(old);
    });
    M(op, "completionBlock", +[](CloudOperation* o, SEL) -> void* { return o ? o->completion : nullptr; });
    ObjcClass* dop = cls("CKDatabaseOperation", op, sizeof(CloudOperation));
    struct Kind {
        const char* cls;
        const char* set;
        const char* get;
        CloudAnswer answer;
    };
    for (const Kind& k : {Kind{"CKFetchRecordZonesOperation", "setFetchRecordZonesCompletionBlock:", "fetchRecordZonesCompletionBlock", CloudAnswer::kResultError},
                          Kind{"CKModifyRecordZonesOperation", "setModifyRecordZonesCompletionBlock:", "modifyRecordZonesCompletionBlock", CloudAnswer::kTwoResultsError},
                          Kind{"CKFetchRecordsOperation", "setFetchRecordsCompletionBlock:", "fetchRecordsCompletionBlock", CloudAnswer::kResultError},
                          Kind{"CKModifyRecordsOperation", "setModifyRecordsCompletionBlock:", "modifyRecordsCompletionBlock", CloudAnswer::kTwoResultsError},
                          Kind{"CKQueryOperation", "setQueryCompletionBlock:", "queryCompletionBlock", CloudAnswer::kResultError},
                          Kind{"CKModifySubscriptionsOperation", "setModifySubscriptionsCompletionBlock:", "modifySubscriptionsCompletionBlock", CloudAnswer::kTwoResultsError},
                          Kind{"CKFetchDatabaseChangesOperation", "setFetchDatabaseChangesCompletionBlock:", "fetchDatabaseChangesCompletionBlock", CloudAnswer::kTwoResultsError},
                          Kind{"CKFetchRecordZoneChangesOperation", "setFetchRecordZoneChangesCompletionBlock:", "fetchRecordZoneChangesCompletionBlock", CloudAnswer::kError}}) {
        ObjcClass* c = cls(k.cls, dop, sizeof(CloudOperation));
        switch (k.answer) {
            case CloudAnswer::kError: M(c, k.set, &cloud_op_result<CloudAnswer::kError>); break;
            case CloudAnswer::kResultError: M(c, k.set, &cloud_op_result<CloudAnswer::kResultError>); break;
            case CloudAnswer::kTwoResultsError: M(c, k.set, &cloud_op_result<CloudAnswer::kTwoResultsError>); break;
        }
        M(c, k.get, &cloud_op_get_result);
    }
    // What an operation is about: nothing is sent, so nothing of it is kept.
    static auto itself = +[](void* self, SEL, void*, void*) { return self; };
    for (const auto& [name, sel] : std::initializer_list<std::pair<const char*, const char*>>{
             {"CKFetchRecordZonesOperation", "initWithRecordZoneIDs:"}, {"CKFetchRecordsOperation", "initWithRecordIDs:"},
             {"CKModifyRecordZonesOperation", "initWithRecordZonesToSave:recordZoneIDsToDelete:"},
             {"CKModifyRecordsOperation", "initWithRecordsToSave:recordIDsToDelete:"}, {"CKQueryOperation", "initWithQuery:"},
             {"CKQueryOperation", "initWithCursor:"},
             {"CKModifySubscriptionsOperation", "initWithSubscriptionsToSave:subscriptionIDsToDelete:"},
             {"CKFetchDatabaseChangesOperation", "initWithPreviousServerChangeToken:"},
             {"CKFetchRecordZoneChangesOperation", "initWithRecordZoneIDs:optionsByRecordZoneID:"},
             {"CKFetchRecordZoneChangesOperation", "initWithRecordZoneIDs:configurationsByRecordZoneID:"}}) {
        M(objc::lookup_class(name), sel, itself);
    }
    CM(objc::lookup_class("CKFetchRecordZonesOperation"), "fetchAllRecordZonesOperation", +[](ObjcClass* c, SEL) -> void* {
        return objc::autorelease_object(static_cast<ObjcObject*>(fw_msg(fw_msg(c, "alloc"), "init")));
    });
    for (const char* s : {"setDatabase:", "setQuery:", "setCursor:", "setZoneID:", "setDesiredKeys:", "setRecordsToSave:", "setRecordIDsToDelete:",
                          "setRecordIDs:", "setRecordZoneIDs:", "setRecordZonesToSave:", "setRecordZoneIDsToDelete:", "setConfiguration:", "setContainer:",
                          "setPreviousServerChangeToken:", "setPerRecordProgressBlock:", "setPerRecordCompletionBlock:", "setRecordFetchedBlock:",
                          "setPerRecordSaveBlock:", "setPerRecordDeleteBlock:", "setRecordMatchedBlock:", "setRecordChangedBlock:"}) {
        M(op, s, +[](void*, SEL, void*) {});
    }
    for (const char* s : {"setSavePolicy:", "setAtomic:", "setResultsLimit:", "setQualityOfService:", "setAllowsCellularAccess:", "setLongLived:",
                          "setQueuePriority:"}) {
        M(op, s, +[](void*, SEL, uint64_t) {});
    }
#undef M
#undef CM

    for (const auto& [symbol, text] : std::initializer_list<std::pair<const char*, const char*>>{
             {"_CKErrorDomain", "CKErrorDomain"}, {"_CKCurrentUserDefaultName", "__defaultOwner__"}, {"_CKOwnerDefaultName", "__defaultOwner__"},
             {"_CKRecordZoneDefaultName", "_defaultZone"}, {"_CKRecordTypeUserRecord", "Users"}, {"_CKRecordTypeShare", "cloudkit.share"},
             {"_CKAccountChangedNotification", "CKAccountChangedNotification"}, {"_CKErrorRetryAfterKey", "CKRetryAfter"},
             {"_CKPartialErrorsByItemIDKey", "CKPartialErrors"}, {"_CKRecordChangedErrorAncestorRecordKey", "AncestorRecord"},
             {"_CKRecordChangedErrorServerRecordKey", "ServerRecord"}, {"_CKRecordChangedErrorClientRecordKey", "ClientRecord"}}) {
        resolver.register_host_library_symbol("CloudKit", symbol, new void*(framework_string_constant(text)));
    }
}
}  // namespace
