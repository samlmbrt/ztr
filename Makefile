.PHONY: debug sanitize release test clean format format-check fuzz valgrind coverage bench cxx-check

# Each target configures every time: cmake is incremental, and a build directory
# left behind by a failed configure would otherwise never be configured again.

debug:
	@cmake --preset debug > /dev/null
	cmake --build build/debug

sanitize:
	@cmake --preset sanitize > /dev/null
	cmake --build build/sanitize

release:
	@cmake --preset release > /dev/null
	cmake --build build/release

test: sanitize
	cd build/sanitize && ctest --output-on-failure

# ztr.h included from C++ and linked against the C library.
cxx-check: release
	$(CXX) -std=c++11 -Wall -Wextra -Werror -Isrc tests/cxx_header_check.cpp \
		build/release/libztr.a -o build/release/cxx_header_check
	./build/release/cxx_header_check

bench:
	@cmake --preset release -DZTR_BUILD_BENCHMARKS=ON > /dev/null
	cmake --build build/release --target ztr_bench
	./build/release/ztr_bench

# libFuzzer needs a clang that ships it. Apple's does not: use Homebrew's LLVM when it
# is installed, otherwise whatever CC or cmake picks (set CC=clang on Linux).
fuzz:
	@cmake --preset fuzz \
		$(if $(shell which /opt/homebrew/opt/llvm/bin/clang 2>/dev/null),-DCMAKE_C_COMPILER=/opt/homebrew/opt/llvm/bin/clang) \
		$(if $(shell which /usr/local/opt/llvm/bin/clang 2>/dev/null),-DCMAKE_C_COMPILER=/usr/local/opt/llvm/bin/clang) \
		> /dev/null
	cmake --build build/fuzz
	@mkdir -p corpus corpus_ops
	@echo "Run: ./build/fuzz/ztr_fuzz corpus/ -max_len=4096 -max_total_time=300"
	@echo "Run: ./build/fuzz/ztr_fuzz_ops corpus_ops/ -max_len=4096 -max_total_time=300"

valgrind: debug
	valgrind --leak-check=full --error-exitcode=1 ./build/debug/ztr_tests
	valgrind --leak-check=full --error-exitcode=1 ./build/debug/ztr_tests_portable_paths

coverage:
	cmake -B build/coverage -DCMAKE_BUILD_TYPE=Debug \
		-DCMAKE_C_FLAGS="--coverage" -DCMAKE_EXE_LINKER_FLAGS="--coverage"
	cmake --build build/coverage
	cd build/coverage && ctest --output-on-failure
	lcov --capture --directory build/coverage --output-file build/coverage/coverage.info
	lcov --remove build/coverage/coverage.info '*/tests/*' --output-file build/coverage/coverage.info
	genhtml build/coverage/coverage.info --output-directory build/coverage/html
	@echo "Coverage report: build/coverage/html/index.html"

format:
	find src tests fuzz benchmarks -name '*.c' -o -name '*.h' | grep -v greatest.h | xargs clang-format -i

format-check:
	find src tests fuzz benchmarks -name '*.c' -o -name '*.h' | grep -v greatest.h | xargs clang-format --dry-run --Werror

clean:
	rm -rf build
