FROM ubuntu:22.04

RUN apt-get update && apt-get install -y build-essential

WORKDIR /app

COPY . .

RUN make

CMD ["./fiber_bench"]