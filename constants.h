#ifndef ALMOND_CONSTANTS_STRUCTURES_HEADER
#define ALMOND_CONSTANTS_STRUCTURES_HEADER

#define MAX_HOSTS 100


typedef struct Constant {
	int id;
	const char* name;
	size_t value;
	//ConstantHandler handler;
} Constant;

#endif

