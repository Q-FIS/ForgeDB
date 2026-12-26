# SEC-6: Experiment — What Does Security Cost?

## 1\. Objective

Measure the runtime overhead introduced by ForgeDB's security protections:

* TLS encryption and authentication.
* TLS session resumption.
* API-key authentication and rate limiting.
* Linux seccomp sandboxing.

All performance measurements must use Release builds and the same machine,
dataset, server configuration, and load-generator configuration.

No performance result should be estimated or fabricated.

## 2\. Experimental Environment

|Property|Value|
|-|-|
|Operating system|TODO|
|CPU|TODO|
|RAM|TODO|
|Compiler|GNU 15.2.0|
|Build configuration|Release|
|TLS version|TLS 1.3 (verify negotiated version)|
|Dataset|TODO|
|Vector dimension|384|
|Load generator|forge-load|
|Server|forgedb|

Record the exact compiler flags, dataset size, connection count,
duration, and server configuration.

## 3\. Measurement Methodology

For every configuration:

1. Build using the Release preset.
2. Start the server with the required security configuration.
3. Warm up the server for at least one second.
4. Run the load test for a fixed duration.
5. Record requests per second, p50, p90, p99 latency, and errors.
6. Repeat each configuration at least five times.
7. Report the median throughput and median p99 latency.

Keep the machine, dataset, concurrency, request payload, and test duration
identical between comparison configurations.

Do not compare runs if the error rates or workloads differ significantly.

## 4\. TLS Handshake Cost

### Objective

Measure the cost of establishing new connections with and without TLS.

### Configurations

|Test|Transport|Connection behavior|
|-|-|-|
|H1|Plain TCP|One request per connection|
|H2|TLS|One request per connection|
|H3|TLS with session resumption|One request per resumed connection|

Use `Connection: close` for these tests.

Verify that session resumption actually occurs. Record whether TLS tickets
or session IDs are used and whether the client successfully reuses sessions.

### Results

|Configuration|Connections/s|p99 latency (ms)|Errors|
|-|-:|-:|-:|
|Plain TCP|Pending|Pending|Pending|
|TLS full handshake|Pending|Pending|Pending|
|TLS resumed session|Pending|Pending|Pending|

### Analysis

A full TLS handshake requires cryptographic operations and communication
between client and server. TLS 1.3 normally completes its handshake in
one network round trip after the TCP connection is established.

Session resumption reduces handshake work. Its actual benefit must be
measured using verified resumed sessions.

## 5\. Steady-State Performance

### Objective

Measure the cost of encryption when connections remain open.

### Workloads

* `GET /health`
* Vector search with dimension 384 and k=10.

### Configurations

|Workload|Plain TCP|TLS|
|-|-:|-:|
|Health requests/s|Pending|Pending|
|Health p99 (ms)|Pending|Pending|
|Vector search requests/s|Pending|Pending|
|Vector search p99 (ms)|Pending|Pending|

Use persistent keep-alive connections and identical connection counts.

### Analysis

TLS overhead is expected to be more visible when connections are repeatedly
created because each connection requires a handshake.

With persistent connections, the handshake is amortized over many requests.
Encryption and decryption still occur for every request, but connection
establishment is no longer repeatedly paid.

## 6\. API-Key Authentication and Rate Limiting

### Objective

Measure the throughput impact of API-key validation and rate limiting.

### Configurations

|Configuration|Requests/s|p99 latency (ms)|Errors|
|-|-:|-:|-:|
|Authentication disabled|Pending|Pending|Pending|
|API keys and rate limiting enabled|Pending|Pending|Pending|

Use identical requests, connections, and rate-limit settings.

Ensure the test remains below the configured rate limit so that rejected
requests do not distort the throughput comparison.

### Analysis

API-key authentication adds token lookup and secret-comparison work.
Rate limiting adds per-key accounting and synchronization.

## 7\. Seccomp Sandbox Overhead

### Objective

Measure the cost of applying the seccomp system-call filter.

### Configurations

|Configuration|Requests/s|p99 latency (ms)|Errors|
|-|-:|-:|-:|
|Sandbox enabled|Pending|Pending|Pending|
|`--no-sandbox`|Pending|Pending|Pending|

Use the same workload and server settings in both configurations.

### Analysis

Seccomp evaluates system calls against a BPF filter. Its overhead depends
on system-call frequency and filter complexity.

The benchmark should measure the complete workload rather than assume
that every request has the same number of system calls.

## 8\. Overall Results

Complete this table after all experiments.

|Protection|Throughput overhead|p99 impact|
|-|-:|-:|
|TLS full handshake|Pending|Pending|
|TLS session resumption|Pending|Pending|
|TLS persistent connections|Pending|Pending|
|API keys and rate limiting|Pending|Pending|
|Seccomp|Pending|Pending|

For throughput overhead, calculate:

`((baseline RPS - protected RPS) / baseline RPS) \* 100`

A positive value represents a throughput reduction.

## 9\. Conclusion

Security protections should not be disabled merely to improve benchmark
numbers.

The final recommendation must be based on measured overhead and the
protection each mechanism provides.

Expected operational priorities:

* Keep TLS enabled for network traffic that requires confidentiality
and server authentication.
* Keep API-key authentication and rate limiting enabled for protected
endpoints.
* Keep seccomp enabled in production.
* Prefer persistent connections and TLS session resumption where
appropriate.

These are security recommendations, not measured performance conclusions.
Replace this section with the final interpretation after collecting results.

## 10\. Reproducibility

Attach the following to the final experiment:

* Exact Release build commands.
* Server startup commands for every configuration.
* Exact `forge-load` commands.
* Raw output from every trial.
* Median calculations.
* Machine and dataset details.
* Confirmation that TLS session resumption was actually used.
* Error counts for every run.
EOF

