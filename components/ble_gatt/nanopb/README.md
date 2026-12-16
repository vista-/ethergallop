# nanopb encoder

These files come from [nanopb 0.4.9.3](https://github.com/nanopb/nanopb/tree/93550bb52a6216a7396d0a168a42b3a88223d811). See [LICENSE.txt](LICENSE.txt).

Only the encoder and common routines are needed. Keeping these sources private to the S3 BLE component avoids a second build system and installing code generation tools for firmware builds. To upgrade, copy the five C and header files plus the license from the matching upstream tag. Update the generator pin and [regenerate and test](../../../docs/refactor/verification.md).
