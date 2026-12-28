# ForgeDB Security Review

**Component:** SEC (Security Review across all components)
**Review status:** In progress
**Scope:** ForgeDB server, client requests, persistent data and security controls

## 1. Purpose

This document records the security review of ForgeDB.

The review examines ForgeDB from an attacker's perspective to identify:

- Assets that require protection.
- Untrusted input sources.
- Potential security threats.
- Existing security protections.
- Missing or ineffective protections.
- Reproducible security weaknesses.

The STRIDE model is used to classify threats.

A potential weakness is not considered a confirmed vulnerability until it has been investigated and reproduced.

## 2. Assets to protect

### 2.1 Database data

ForgeDB must protect stored database records, indexes, snapshots and write-ahead logs from unauthorized access, modification and corruption.

### 2.2 Service availability

ForgeDB must remain available to legitimate clients, even when receiving malformed requests, excessive connections or resource-intensive operations.

### 2.3 API keys and secrets

API keys must be protected from unauthorized disclosure and misuse. Authentication must not expose secret information through observable response behaviour.

## 3. Untrusted input sources

The following sources must be treated as untrusted:

| Input source | Examples | Components requiring review |
|---|---|---|
| HTTP requests | Headers, paths, bodies, JSON, query parameters | HTTP, APP, SEC |
| Client connections | Connection count, timing, incomplete requests | CONN, HTTP |
| Data directory | WAL files, snapshots and other persisted files | WAL, SNAP, storage |
| Replica log | Replication records and incoming replica data after CLI-8 | CLI, WAL, relevant replication components |
| Authentication input | API keys and authorization headers | SEC, HTTP, APP |

All request bytes must be validated before being trusted or used.

## 4. STRIDE threat analysis

### 4.1 Spoofing

**Threat:** An attacker pretends to be an authorized client.

Potential attacks:

- Using an invalid API key.
- Reusing a stolen API key.
- Attempting to bypass authentication.
- Comparing authentication responses for valid and invalid keys.

Existing protections to verify:

- API-key authentication.
- Secret comparison using `constant_time_equals()`.
- Authentication before protected operations.

Potential gaps:

- Missing authentication.
- Inconsistent authentication across endpoints.
- Secret leakage through timing or error responses.

### 4.2 Tampering

**Threat:** An attacker modifies database data or persistent files without authorization.

Potential attacks:

- Submitting IDs containing `../`.
- Submitting IDs containing NUL bytes.
- Sending invalid UTF-8.
- Modifying or damaging WAL and snapshot files.
- Supplying malformed JSON.

Existing protections to verify:

- Input validation.
- Path validation.
- File integrity and recovery checks.
- Correct handling of malformed persistent data.

Potential gaps:

- Unsafe path construction.
- Incorrect handling of malformed data.
- Inadequate persistence validation.

### 4.3 Repudiation

**Threat:** An attacker performs an action but the system cannot provide sufficient evidence of what happened.

Potential attacks:

- Performing unauthorized operations without sufficient audit records.
- Repeated authentication failures without useful security logs.
- Modifying data without traceable operation records.

Existing protections to verify:

- Server logs.
- Authentication failure logging.
- Operation records and persistence metadata.

Potential gaps:

- Missing security audit records.
- Insufficient information to investigate suspicious activity.

### 4.4 Information Disclosure

**Threat:** Sensitive information becomes accessible to unauthorized clients.

Potential attacks:

- Obtaining API keys through error messages.
- Reading database data without authorization.
- Triggering errors that reveal internal paths or implementation details.
- Exploiting malformed input to expose memory or internal information.

Existing protections to verify:

- Authentication and authorization.
- Safe error messages.
- Secure handling of secrets.
- File access restrictions.

Potential gaps:

- Sensitive information in logs.
- Excessive error details.
- Unauthorized data access.

### 4.5 Denial of Service

**Threat:** An attacker exhausts server resources or prevents legitimate clients from using ForgeDB.

Potential attacks:

- Extremely large `k`.
- Large vector requests with `dim=4096`.
- Request bodies of approximately 1 MiB.
- Deeply nested JSON.
- Thousands of simultaneous connections.
- Very slow clients.
- Requests that never complete.

Existing protections to verify:

- Rate limiting.
- Request-size limits.
- Connection limits.
- Timeouts.
- Bounded queues.
- Resource limits.

Potential gaps:

- Unbounded memory allocation.
- Missing request timeouts.
- Excessive connection consumption.
- CPU-intensive parsing or computation.

### 4.6 Elevation of Privilege

**Threat:** An attacker obtains permissions beyond those assigned to their identity.

Potential attacks:

- Calling privileged endpoints without authentication.
- Accessing administrative operations as an ordinary client.
- Exploiting unsafe file access.
- Attempting to escape process restrictions.

Existing protections to verify:

- Authentication and authorization.
- Privilege dropping.
- `no_new_privs`.
- Seccomp restrictions.
- File-system access restrictions.

Potential gaps:

- Missing authorization checks.
- Incorrect privilege configuration.
- Excessive system-call permissions.

## 5. Existing SEC mechanisms

The current SEC public interface declares:

| Mechanism | Interface | Purpose |
|---|---|---|
| Rate limiter | `RateLimiter` | Restricts request frequency |
| Secret comparison | `constant_time_equals()` | Reduces timing leakage during secret comparison |

The rate limiter interface provides:

- `allow()`
- `retry_after()`
- `forget_idle()`
- `tracked_keys()`

The implementation and production integration must be verified before these mechanisms are considered active protections.

Additional sandbox mechanisms found in the SEC unit-test source include:

- `drop_privileges()`
- `configure_resource_limits()`
- `enable_no_new_privileges()`
- `install_seccomp_filter()`

Their invocation in the production startup path remains to be verified.

## 6. Security attack test plan

The following attacks must be attempted.

| No. | Attack | Intended security property |
|---:|---|---|
| 1 | Extremely large `k` | Input/resource validation |
| 2 | Huge vector request | Memory and resource limits |
| 3 | Deeply nested JSON | Parser robustness |
| 4 | ID containing `../` | Path safety |
| 5 | ID containing NUL | Input validation |
| 6 | Invalid UTF-8 | Input validation |
| 7 | Thousands of connections | Availability |
| 8 | Thousands of connections with `--io epoll` | Availability |
| 9 | Very slow client | Connection timeout |
| 10 | Never-ending request | Request timeout |
| 11 | Damaged log at startup | Persistence integrity |
| 12 | Damaged snapshot at startup | Persistence integrity |
| 13 | Correct and incorrect API-key timing comparison | Authentication timing behaviour |

## 7. Attack results

**Status: Pending execution.**

No attack result is recorded as successful or failed until the corresponding test has actually been executed.

| No. | Attack | Result | Evidence |
|---:|---|---|---|
| 1 | Huge k | Pending | Not tested |
| 2 | Huge vector | Pending | Not tested |
| 3 | Deeply nested JSON | Pending | Not tested |
| 4 | Traversal ID | Pending | Not tested |
| 5 | NUL ID | Pending | Not tested |
| 6 | Invalid UTF-8 | Pending | Not tested |
| 7 | Thousands of connections | Pending | Not tested |
| 8 | Thousands of connections with epoll | Pending | Not tested |
| 9 | Very slow client | Pending | Not tested |
| 10 | Never-ending request | Pending | Not tested |
| 11 | Damaged log at startup | Pending | Not tested |
| 12 | Damaged snapshot at startup | Pending | Not tested |
| 13 | API-key timing comparison | Pending | Not tested |

## 8. Vulnerability reporting

Every confirmed security weakness must be reported through a separate GitHub issue.

Each issue must include:

- A clear vulnerability description.
- The affected component.
- Reproduction steps or a test case.
- Expected behaviour.
- Actual observed behaviour.
- Impact and potential security consequences.
- Relevant logs or test output, with secrets removed.

Use the appropriate component label. SEC-owned weaknesses should be reported to SEC. Weaknesses belonging to APP, HTTP, CONN, WAL, SNAP or other components should be reported to their respective owners.

Do not implement fixes outside SEC ownership without authorization from the responsible owner.

## 9. Review completion criteria

The review is complete when:

1. All 13 planned attacks have been attempted.
2. Every result has actual test evidence.
3. Confirmed weaknesses have individual GitHub issues.
4. Issues are assigned to the appropriate component owners.
5. Existing protections have been verified against production code.
6. Unverified protections and remaining risks are documented.

## 10. Conclusion

This document establishes the threat model and security-testing plan for ForgeDB.

The review remains in progress until the planned attacks have been executed and their results documented. No claim of complete security or complete attack prevention is made.
