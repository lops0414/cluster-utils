import std;
import utils.aver;
import utils.primitives;
import utils.property;
import utils.concurrency;
import utils.console;
import utils.timer;
import utils.lazy;

int main() {
	try {
		Test::aver_test::run();
		Test::primitives::run();
		Test::property::run();
		Test::concurrency::run();
		Test::console::run();
		Test::timer::run();
		Test::lazy::run();
	}
	catch (const std::exception& e) {
		std::cerr << "[modules_test] UNCAUGHT EXCEPTION: " << typeid(e).name()
			<< ": " << e.what() << "\n";
		std::cerr.flush();
		return 1;
	}
	catch (...) {
		std::cerr << "[modules_test] UNCAUGHT UNKNOWN EXCEPTION\n";
		std::cerr.flush();
		return 1;
	}
	std::cout << "[modules_test] ALL PASSED\n";
	std::cout.flush();
	return 0;
}
