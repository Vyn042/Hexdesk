#!/bin/sh
set -e
cd "$(dirname "$0")"
mkdir -p build
${CXX:-g++} -std=c++17 -O2 -Wall -pthread -o build/hexdesk src/*.cpp -lX11 -lXext -lXtst
echo "OK : build/hexdesk"
