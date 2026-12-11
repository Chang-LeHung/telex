PKG_NAME = telex
PKG_DIR = telex

build:
	@uv build

build_debug: compile_commands
	@export TELEX_FLAGS="-g -O0 -DDEBUG" && export CFLAGS="-g -O0" && export CXXFLAGS="-g -O0" && uv build

clean:
	make -C src/$(PKG_DIR)/telexsys clean
	rm -rf dist build compile_commands.json src/$(PKG_NAME).egg-info .coverage .coverage.* *.svg *.folded coverage.xml htmlcov

sync:
	@uv sync

install:
	@uv sync

docs:
	@make -C docs html

clear_docs:
	@make -C docs clean

compile_commands:
	@export TELEX_FLAGS="-DTELEX_TEST -g -O0" && bear -- uv run --no-sync python setup.py build_ext --inplace

lint:
	@uv run --no-sync ruff check src/ tests/
	@uv run --no-sync ruff format --check src/ tests/

TEST_DIR := tests
TEST_FILES := $(shell find $(TEST_DIR) -maxdepth 1 -name 'test_*.py')

coverage:
	@start=$$(date +%s.%N); \
	for file in $(TEST_FILES); do \
		echo "Running $$file"; \
		TELEX_SUPPRESS_OUTPUT=1 uv run --no-sync coverage run --parallel-mode --source=telex -m unittest $$file || exit 1; \
	done; \
	uv run --no-sync coverage combine; \
	uv run --no-sync coverage report; \
	uv run --no-sync coverage html; \
	uv run --no-sync coverage xml; \
	end=$$(date +%s.%N); \
	elapsed=$$(echo "$$end - $$start" | bc); \
	printf "COVERAGE TIME: %.3f seconds\n" $$elapsed

test:
	@start=$$(date +%s.%N); \
	make -C src/$(PKG_DIR)/telexsys test || exit 1; \
	for file in $(TEST_FILES); do \
		echo "Running $$file"; \
		TELEX_SUPPRESS_OUTPUT=1 uv run --no-sync python -m unittest $$file || exit 1; \
	done; \
	end=$$(date +%s.%N); \
	elapsed=$$(echo "$$end - $$start" | bc); \
	printf "TEST TIME: %.3f seconds\n" $$elapsed

.PHONY: build build_debug clean sync install docs clear_docs compile_commands lint coverage test
