# sudo apt-get install libopus-dev libavresample-dev libswresample-dev libspeexdsp-dev

CROSS_COMPILE =

objs := control_center.o websocket_client.o ipc_udp.o http.o uuid.o mcp_client.o camera_tool.o robot_behavior.o

app = control_center
all: ${app}
${app}: $(objs)
	${CROSS_COMPILE}g++ -o $@ $^ -lboost_system -lssl -lcrypto -lpthread  -lcurl


# 需要判断是否存在依赖文件
# .main.o.d .sub.o.d
dep_files := $(foreach f, $(objs), .$(f).d)
dep_files := $(wildcard $(dep_files))

# 把依赖文件包含进来
ifneq ($(dep_files),)
  include $(dep_files)
endif


%.o : %.c
	${CROSS_COMPILE}gcc -g -I ./  -Wp,-MD,.$@.d -g -c -o $@  $<

%.o : %.cpp
	${CROSS_COMPILE}g++ -std=gnu++17 -g -I ./  -Wp,-MD,.$@.d -g -c -o $@  $<

clean:
	rm *.o ${app} robot_behavior_test -f

distclean:
	rm  $(dep_files) *.o ${app} robot_behavior_test -f

opus_test: opus.cpp
	g++ -std=gnu++17 -DTEST -I ./  -o $@ $^ -lopus  -lspeexdsp

robot_behavior_test: robot_behavior_test.cpp robot_behavior.cpp
	${CROSS_COMPILE}g++ -std=gnu++17 -g -I ./ -o $@ $^ -lpthread
