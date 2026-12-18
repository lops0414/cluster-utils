import std;
import utils.aver;
import utils.concurrency;
import utils.property;
import utils.console;
import utils.timer;

int main() {
	Test::aver_test::run();
	Test::concurrency::run();
	Test::property::run();
	Test::console::run();
	Test::timer::run();
	std::cout << "[modules_test] ALL PASSED\n";
	return 0;
}
