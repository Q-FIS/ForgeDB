
#include "forge/security.hpp"       // Includes the RateLimiter class declaration.

#include <algorithm>                // Provides min().
#include <cmath>                    // Provides isfinite().
#include <stdexcept>                // Provides invalid_argument().

using namespace std;                // Allows us to use standard library names without std::.

namespace forge {                   // Starts the forge namespace.

// Constructor: creates a RateLimiter with a refill rate and maximum capacity.
RateLimiter::RateLimiter(double rate_per_second, double burst)
    : rate_(rate_per_second),       // Stores the number of tokens added per second.
      burst_(burst)                 // Stores the maximum number of tokens in a bucket.
{
    // Checks whether the refill rate or bucket capacity is invalid.
    if (!isfinite(rate_) || rate_ <= 0.0 ||
        !isfinite(burst_) || burst_ < 1.0) {

        // Throws an exception if the configuration is invalid.
        throw invalid_argument("Invalid rate limiter configuration");
    }
}

// Checks whether a request from a particular client is allowed.
bool RateLimiter::allow(string_view key, Clock::time_point now)
{
    // Locks the mutex so multiple threads cannot modify the map simultaneously.
    lock_guard<mutex> lock(mutex_);

    // Searches for the bucket belonging to the given client key.
    auto it = buckets_.find(key);

    // Checks whether this client is accessing the server for the first time.
    if (it == buckets_.end()) {

        // Creates a new bucket with full tokens and records both timestamps.
        Bucket new_bucket{burst_, now, now};

        // Inserts the new bucket into the map and stores its iterator.
        it = buckets_.emplace(string(key), new_bucket).first;
    }

    // Gets the bucket belonging to the current client.
    Bucket& bucket = it->second;

    // Calculates the elapsed time in seconds since the previous refill.
    double elapsed_seconds =
        chrono::duration<double>(now - bucket.last_refill).count();

    // Checks whether time has passed since the last refill.
    if (elapsed_seconds > 0.0) {

        // Calculates how many tokens should be added.
        double tokens_to_add = elapsed_seconds * rate_;

        // Adds tokens but never allows the bucket to exceed its capacity.
        bucket.tokens = min(burst_, bucket.tokens + tokens_to_add);

        // Updates the time of the most recent refill.
        bucket.last_refill = now;
    }

    // Updates the last time this client was seen.
    bucket.last_seen = now;

    // Checks whether the bucket contains at least one complete token.
    if (bucket.tokens >= 1.0) {

        // Consumes exactly one token for the accepted request.
        bucket.tokens -= 1.0;

        // Returns true because the request is allowed.
        return true;
    }

    // Returns false because there are not enough tokens.
    // No token is consumed when the request is rejected.
    return false;
}

// Calculates how long a client must wait before receiving one complete token.
RateLimiter::Clock::duration
RateLimiter::retry_after(string_view key, Clock::time_point now) const
{
    // Locks the mutex to safely read the shared bucket map.
    lock_guard<mutex> lock(mutex_);

    // Searches for the bucket belonging to the requested client.
    auto it = buckets_.find(key);

    // If the client has no bucket, it would start with a full bucket.
    if (it == buckets_.end()) {

        // Returns zero because no waiting is required.
        return Clock::duration::zero();
    }

    // Gets a read-only reference to the client's bucket.
    const Bucket& bucket = it->second;

    // Copies the current token count for calculation.
    double available_tokens = bucket.tokens;

    // Calculates the time elapsed since the last recorded refill.
    double elapsed_seconds =
        chrono::duration<double>(now - bucket.last_refill).count();

    // Checks whether time has passed since the previous refill.
    if (elapsed_seconds > 0.0) {

        // Calculates the tokens that would have been added by now.
        // This is only a calculation; the actual bucket is not modified.
        available_tokens = min(
            burst_,
            available_tokens + elapsed_seconds * rate_
        );
    }

    // Checks whether at least one complete token is available.
    if (available_tokens >= 1.0) {

        // Returns zero because the client can retry immediately.
        return Clock::duration::zero();
    }

    // Calculates the number of seconds needed to obtain one complete token.
    double wait_seconds = (1.0 - available_tokens) / rate_;

    // Converts the calculated seconds into the clock's duration type.
    return chrono::ceil<Clock::duration>(
    chrono::duration<double>(wait_seconds)
);
}

// Removes client buckets that have been inactive for the specified duration.
void RateLimiter::forget_idle(Clock::time_point now, Clock::duration idle)
{
    // Locks the mutex before modifying the shared map.
    lock_guard<mutex> lock(mutex_);

    // Creates an iterator pointing to the first bucket.
    auto it = buckets_.begin();

    // Continues looping until all buckets have been checked.
    while (it != buckets_.end()) {

        // Calculates how long the current client has been inactive.
        auto inactive_time = now - it->second.last_seen;

        // Checks whether the client has been inactive for at least the idle duration.
        if (inactive_time >= idle) {

            // Removes the inactive bucket and returns an iterator to the next entry.
            it = buckets_.erase(it);
        }
        else {

            // Keeps the bucket and moves the iterator to the next entry.
            ++it;
        }
    }
}

// Returns the total number of client buckets currently stored.
size_t RateLimiter::tracked_keys() const
{
    // Locks the mutex before reading the shared map.
    lock_guard<mutex> lock(mutex_);

    // Returns the number of entries present in the map.
    return buckets_.size();
}

// Compares two secrets without revealing the position of the first mismatch.
bool constant_time_equals(string_view a, string_view b)
{
    // Checks whether both strings have the same length.
    if (a.size() != b.size()) {

        // Returns false immediately because their lengths are different.
        return false;
    }

    // Creates a variable to accumulate differences between corresponding bytes.
    unsigned char diff = 0;

    // Loops through every character of both strings.
    for (size_t i = 0; i < a.size(); i++) {

        // XOR compares the corresponding bytes.
        // OR accumulates any differences without stopping the loop.
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }

    // Returns true if no differences were found; otherwise returns false.
    return diff == 0;
}

} // namespace forge                 // Ends the forge namespace.
