test_es : test_es.cc icsearch.hpp logger.hpp
	g++ -std=c++17 test_es.cc -o $@ -lelasticlient -lcpr -ljsoncpp -lspdlog -lfmt -lpthread

clean :
	rm -f test_es

.PHONY : clean