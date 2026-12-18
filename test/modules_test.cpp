import std;
import aver;
import concurrency;
import property;
import console;
import timer;

int main() {
	Test::aver_test::run();
	Test::concurrency::run();
	Test::property::run();
	Test::console::run();
	Test::timer::run();
	std::cout << "[modules_test] ALL PASSED\n";
	return 0;
}
