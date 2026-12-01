FROM ubuntu:22.04

RUN apt-get update \
    && apt-get install -y --no-install-recommends build-essential \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY . .

RUN make variants guard_test

# The benchmark pins threads to CPU ids passed as arguments. If you restrict the
# container with --cpuset-cpus, pass ids from that set. The kernel-side figures
# are sensitive to host load and to any CPU quota, so run on an idle machine
# without --cpus for numbers worth quoting.
CMD ["sh", "-c", "./guard_test maps && ./guard_test overflow && ./fiber_bench 2 4"]
