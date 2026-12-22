#pragma once

// Sample driver key supplied for development. Replace with the production key
// before shipping; the literal is XOR-encrypted at compile time by CVM_OBF_A so
// the plaintext never appears in the built executable. The environment variable
// JCC_DRIVER_KEY overrides this at runtime (useful for rotation/testing).
#define JCC_SAMPLE_DRIVER_KEY "iAVXsCoN7SwDuqwCqzA5dSWdJ5IVe2mH"
#define JCC_DRIVER_KEY_ENV L"JCC_DRIVER_KEY"
