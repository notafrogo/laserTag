# Laptop tests for the mesh core (no Zephyr, no hardware).
#   make -C tests/mesh
CC      ?= cc
CFLAGS  := -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
           -I../../common/include
OUT     := build

.PHONY: test clean
test: $(OUT)/sim_test
	./$(OUT)/sim_test

$(OUT)/sim_test: sim_test.c ../../common/src/mesh_core.c ../../common/include/mesh_core.h ../../common/include/protocol.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) sim_test.c ../../common/src/mesh_core.c -o $@

clean:
	rm -rf $(OUT)
