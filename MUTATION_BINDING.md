# Experimental native mutation binding

Branch: `9.00.00.00`, DuckDB: `v1.5.3`.

The default build excludes this probe. Explicitly opt in with:

```sh
cmake -S duckdb -B build/release -DPG_ADAPTER_MUTATION_BINDING_EXPERIMENTAL=ON
cmake --build build/release --target pg_adapter_loadable_extension -j 4
```

The experimental extension registers `pg_bind_mutation_probe(VARCHAR)`, which
returns one `binding` VARCHAR containing a versioned JSON document. The input
SQL can be passed as a query parameter. The table function bind callback invokes
DuckDB Parser and Binder directly. It does not optimize, create a physical DML
plan, execute the submitted statement, or evaluate bound expressions. The query
execution callback only emits the copied document; it retains no catalog or
expression pointers after binding finishes.

Version 2 accepts single INSERT VALUES with an explicit complete column list,
single-table UPDATE and DELETE, and Boolean/SmallInt/Integer/BigInt/Varchar
target types. Version 1 was the INSERT-only prototype; consumers must explicitly
support version 2. Literals, primitive casts and dense numeric parameters are
supported. UPDATE assignments can also reference columns. Conditions accept
basic comparisons and AND/OR. The document
contains the resolved DuckDB catalog/schema/table, DuckDB entry OID, table/input
columns, expected types, physical column-index map, inferred parameter types,
and pre-optimizer logical operators, column bindings, casts and literal values.
UPDATE includes physical write-column indices and its delete/insert rewrite
flag. UPDATE/DELETE include filter expressions and GET scan-column mappings,
including virtual row identifiers. Every GET must refer to the same resolved
target entry; joins and additional sources are not exported. Virtual row IDs
are diagnostic facts, not synthesized native PostgreSQL identity predicates.
No literal is evaluated to erase a cast. Payloads may contain submitted values;
do not put documents in logs or audit records.

The probe rejects generated/default columns, visible DuckDB constraints,
functions, macros, arithmetic functions, SELECT sources, CTEs, RETURNING,
conflicts, UPDATE FROM, DELETE USING,
unsupported types, named/sparse parameters and multiple statements. It bounds
input length, row/value count, expression/plan depth, exported node count and
document length. Errors report only a fixed phase and generic rejection, not
the parser/binder cause or original SQL. Binding metadata can still involve
backend I/O; checking interruption before/after binding does not establish a
complete native cancellation deadline.

Every v2 probe result is `purpose=binding_probe`, `execution_eligible=false`. A DuckDB OID
is not a native PostgreSQL table OID/version or a production mutation Stamp.
The probe does not prove original PostgreSQL types, source defaults/constraints,
collation, source metadata freshness, external DDL serialization, complete
dependency versioning or connector equivalence. It is not a production Binder
and must not be installed in public query endpoints or used to enable writes.

The federated-query-engine integration tests exercise the actual extension:

```sh
FQE_MUTATION_BINDING_EXTENSION=/path/to/experimental/pg_adapter.duckdb_extension \
  go test -mod=vendor ./internal/initiators/duckdb/biz \
  -run '^TestNativeMutationBindingProbe$' -count=1 -v
```

For disposable native PostgreSQL READ_ONLY ATTACH validation, additionally set
`FQE_MUTATION_BINDING_POSTGRES_EXTENSION` to the v1.5.3 postgres_scanner extension
and `MUTATION_POSTGRES_TEST_DSN_FILE` to a private DSN file; run
`TestNativePostgresMutationBindingProbe`. This creates and cleans a unique schema
in the source. Absent configuration is explicitly skipped, never reported as a
successful native backend check.

The Go `internal/mutation.DecodeBindingProbe` reader pins version 2 and DuckDB
v1.5.3, rejects missing/true execution eligibility, unknown fields, repeated
JSON keys and extra documents, checks bounded plan/expression shapes, resolves
column bindings against descendant producers, and validates inferred parameter
types and target-column mappings. It preserves casts symbolically; it does not
evaluate a failing cast. `BindingProbe` is a separate type from `BoundMutation`
and has no source Stamp or production Binder implementation.

Both local and native PostgreSQL tests seed duplicate rows before binding
UPDATE/DELETE, then verify count, integer sum, boolean values and text contents
are unchanged. Empty and whole-table predicates, alias/column assignments and
typed conditions are exercised without executing the submitted mutation.

After copying an experimental artifact to a private test directory, restore
the ordinary release build with `PG_ADAPTER_MUTATION_BINDING_EXPERIMENTAL=OFF`.
`TestNativeMutationBindingReleaseGate`, configured with
`FQE_MUTATION_BINDING_RELEASE_EXTENSION`, verifies probe absence and the existing
pg_adapter compatibility function. Do not overwrite deployed extension assets
with the experimental build. iSYS remains query-only.

The Go consumer now also exposes `DecodeProbeIR` in the engine's
`internal/mutation` package. It resolves projection/VALUES/scan bindings into a
separate diagnostic `ProbeIRCandidate`, preserving casts and rejecting user
rowid references, UPDATE delete/insert rewrites and excessive expanded trees.
It does not supply PostgreSQL metadata or stamps and cannot act as a production
Binder. The authorization now follows restricted identity/integer-widening/NULL cast
structures; the SQL generator additionally requires an exact cast signature and
child rules. Other cast pairs remain rejected, with no default certification.
Native integration tests validate this mapping, including reordered INSERT
columns and aliased UPDATE column assignments. No extension contract or normal
release registration changes are required for this consumer addition.

The engine additionally offers `AssociatePostgresProbe`: it checks a supplied
native/source identity association against original PostgreSQL catalog metadata,
including physical column order and separate database/relation OIDs, then seals
a diagnostic `PostgresProbePlan` with real source types/nullability. Parse OIDs
and typed Bind values are supported as independent snapshots. It has no Execute
method and does not implement Binder. The supplied association is not a proof of
production attachment/source identity, DDL coordination or cast equivalence.
Native PG fixture tests exercise this association and Bind without executing
the submitted mutations; source DDL rejects a stale metadata stamp.

Use the matching `duckdb-postgres` branch `9.00.00.00` for native PG probe
validation. Its `PostgresTableEntry::BindUpdateConstraints` explicitly initializes
`LogicalUpdate::update_is_del_and_insert` to false for native UPDATE planning.
The previous empty callback left this field uninitialized, causing intermittent
probe mapping rejection. Do not relax Go's rewrite or identity checks. Load the
rebuilt postgres_scanner artifact from a private test directory, not a deployed
extension. Cross-type explicit parameter casts such as `CAST($1 AS SMALLINT)`
remain rejected when the probe cannot export complete native parameter facts.

The native probe now validates parameter cardinality and supported non-SQLNULL
shared specifications in a fixed `parameters` phase after Binder returns. Each
parameter occurrence must have the same return type as its shared specification;
the exporter never replaces a conflicting occurrence type with that specification.
Cast `source_type` is obtained from the same checked child type. Repeated
parameters in the same context are supported; conflicting contexts are rejected
with a generic phase-only error, without SQL, values or native error details.

Cross-type parameter casts still need a separate symbolic native typed-parameter
binding/rebinding contract. DuckDB's `BoundCastExpression::AddCastToTypeInternal`
can invalidate a shared parameter specification on a second target type and
change the occurrence type without retaining a cast node. Value-based rebind
replaces parameters with constants. Neither typed NULL, SQL AST reconstruction
nor occurrence-only inference supplies the missing native facts; this is not
merely an omitted JSON field. The probe continues to reject these inputs.

The diagnostic IR consumer normalizes n-ary AND/OR to balanced binary trees
while preserving leaf order and mixed boundaries. Extra nodes and final depth
are budgeted. Native PG tests compare generated Boolean predicates against
DuckDB over TRUE/FALSE/NULL combinations using SELECT only, without executing
the generated DELETE. Explicit operator/leaf certification is still required.

The engine's `TestNativeMutationServiceLive` additionally runs the associated
native binding through Service and actual PostgreSQL CRUD in a unique disposable
schema. Its Binder, grants, rules and audit sink exist only in the test binary.
A separately held SHARE UPDATE EXCLUSIVE lock guards the target from metadata
read/binding through execution while the write connection stays in autocommit.
This fixture ownership is not production certification or a public write route.
Run the engine's `scripts/verify-mutation-live.sh` with experimental, matching
postgres_scanner and normal OFF release artifacts plus a disposable private DSN
file. Every required native/live/release check must run and pass; skip or absent
tests fail the gate. The reply-loss fixture requires explicit `sslmode=disable`
in an isolated network; TLS needs independent validation.

The live gate now also requires `TestNativePostgresProtocolLive`: real lib/pq
and pgproto3 TCP clients exercise the reusable FedClient mutation protocol,
sealed symbolic Parse and independent typed Bind, then actual source CRUD.
Write authorization follows successful service login; no external write RBAC
API is required. A source login with SELECT only returns PostgreSQL 42501 on
DELETE, and a real CancelRequest cancels a confirmed row-lock wait. The source
fixture needs CREATEROLE and cleans the temporary role/schema/listener.
Native Binder/association/DDL ownership and expression rules are still test
fixtures; ordinary application bootstrap and iSYS remain query-only.

## Restricted PostgreSQL runtime binding (v3)

The same explicit experimental ON build also registers
`pg_bind_postgres_mutation(VARCHAR)`. It reuses the bounded native pre-optimizer
facts but requires an explicit catalog.schema.table target in a PostgreSQL
catalog. Its separate v3 contract has purpose=postgres_mutation_binding,
execution_eligible=true, qualified_target=true and catalog_type=postgres.
Eligibility only permits entry into the engine coordinator; it never authorizes
sending SQL. No physical native mutation plan is executed by this function.

The engine's DecodePostgresNativeBinding accepts only v3, while DecodeBindingProbe
continues accepting only diagnostic v2. PostgresNativeBinder requires the actual
catalog owner/source configuration, epochs, original source metadata and explicit
certification. The initial runtime profile is postgres-16.15-restricted-v1 with
DuckDB v1.5.3. Source execution uses a single fixed connection transaction and an
already-bound named PostgreSQL portal before metadata/epoch verification.

TestPostgresCRUDRuntimeLive validates this actual runtime and PG client path.
The ordinary release remains OFF; keep the ON artifact separate and explicitly
supply it only to a configured CRUD runtime. iSYS and HTTP remain query-only.
TLS is outside the current stage. See federated-query-engine/docs/CRUD代理live验证.md
for the unified 22-event live gate and configuration limitations.
