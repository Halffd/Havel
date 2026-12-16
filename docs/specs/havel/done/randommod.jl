    random.num()           // float in [0, 1)
    random.num(max)        // float in [0, max)
    random.num(min, max)   // float in [min, max)

    random.int(max)       // int in [0, max]
    random.int(min, max)  // int in [min, max]

    random.range(stop)    // int in [0, stop)
    random.range(start, stop) // int in [start, stop)
    random.range(start, stop, step) // int with step
    Seeding
    javascript
    random.seed(42)           // seed from int
    random.seed("abc")        // seed from string
    random.seed([1,2,3])      // seed from array
    random.getSeed()          // get current seed value
    Distributions
    javascript
    random.normal()           // normal distribution (mean=0, std=1)
    random.normal(mean, std)  // normal with parameters
    random.exp(lambda)        // exponential distribution
    random.uniform(min, max)  // uniform (same as random())
    random.gamma(shape, scale)// gamma distribution
    random.beta(a, b)         // beta distribution
    random.poisson(lambda)    // poisson distribution
    Array/List Operations
    javascript
    random.choice(arr)        // random element
    random.choices(arr, k)    // k random elements with replacement
    random.sample(arr, k)     // k random elements without replacement
    random.shuffle(arr)       // shuffle in place
    random.shuffled(arr)      // return shuffled copy
    random.permutation(n)     // shuffled array of 0..n-1
    Weighted Random
    javascript
    random.weighted(weights)  // index from weighted list
    random.weightedChoice(arr, weights) // element from weighted list
    Utility
    javascript
    random.bool()             // true/false with 50% chance
    random.bool(probability)  // true with given probability (0-1)
    random.byte()             // random byte (0-255)
    random.bytes(n)           // array of n random bytes
    Constants
    javascript
    random.RAND_MAX           // maximum value from underlying generator
    Shorthand (if you want convenience)
    javascript
    rand()          // alias
    randint(min, max)  // alias
    choice(arr)     // alias

    // In random module
    #include <fstream>
    #include <random>

    class Random {
        std::mt19937 rng;
        
    public:
        Random() {
            std::ifstream urandom("/dev/urandom", std::ios::binary);
            if (urandom) {
                std::seed_seq::result_type seed[std::mt19937::state_size];
                urandom.read(reinterpret_cast<char*>(seed), sizeof(seed));
                rng.seed(std::seed_seq(seed, seed + std::mt19937::state_size));
            } else {
                // Fallback to time-based seed
                rng.seed(std::chrono::steady_clock::now().time_since_epoch().count());
            }
        }
        
        void seed(uint64_t s) { rng.seed(s); }
        double random() { 
            return std::uniform_real_distribution<>(0.0, 1.0)(rng);
        }
        int randint(int min, int max) {
            return std::uniform_int_distribution<>(min, max)(rng);
        }
    };
    Why /dev/urandom over rand()?

    Better randomness (not predictable)

    No global state issues

    Thread-safe if each generator has its own state

    Fallback for Windows: Use BCryptGenRandom or rand_s

